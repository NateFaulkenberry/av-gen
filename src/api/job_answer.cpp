#include "api/job_answer.hpp"

#include "api/answer_parts.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace avgen::api {

using nlohmann::json;

namespace {

constexpr std::size_t kWorst = 8;      // the problems told in words
constexpr std::size_t kFiles = 5;      // the files named
constexpr std::size_t kShort = 10'000;  // a record this small is sent as it is, with its verdict

// `j[a][b]...`, or null.
const json& in(const json& j, std::initializer_list<const char*> path) {
    static const json kNothing;
    const json* at = &j;
    for (const char* key : path) {
        if (!at->is_object()) {
            return kNothing;
        }
        const auto it = at->find(key);
        if (it == at->end()) {
            return kNothing;
        }
        at = &*it;
    }
    return *at;
}

std::int64_t whole(const json& j) { return j.is_number() ? static_cast<std::int64_t>(j.get<double>()) : 0; }

// "21, 22, 23 and 37 more"
std::string some(const json& list, std::size_t all, std::size_t most = 12) {
    std::string out;
    std::size_t shown = 0;
    for (const json& v : list) {
        if (shown == most) {
            break;
        }
        const std::string text = v.is_string()  ? v.get<std::string>()
                                 : v.is_array() ? fmt::format("{}", some(v, v.size()))
                                                : v.dump();
        out += (shown == 0 ? "" : v.is_array() ? "; " : ", ") + text;
        ++shown;
    }
    return all > shown && shown > 0 ? fmt::format("{} and {} more", out, all - shown) : out;
}

class Problems {
public:
    void add(int rank, std::string text) { all_.emplace_back(rank, std::move(text)); }
    [[nodiscard]] std::size_t count() const { return all_.size(); }
    json take() {
        std::stable_sort(all_.begin(), all_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        json worst = json::array();
        for (std::size_t i = 0; i < std::min(all_.size(), kWorst); ++i) {
            std::string text = all_[i].second;
            if (text.size() > 400) { // the whole of it stays in the record
                std::vector<json> ignored;
                text = firstPart(json(text), 400, "", ignored).get<std::string>() + "...";
            }
            worst.push_back(std::move(text));
        }
        return json{{"count", all_.size()}, {"worst", std::move(worst)}};
    }

private:
    std::vector<std::pair<int, std::string>> all_; // how much it matters (0 the most), and what it is
};

void rehearsalProblems(const json& r, Problems& out) {
    const auto counted = [&](int rank, const json& of, const char* list, const char* what) {
        if (const auto n = whole(in(of, {"count"})); n > 0) {
            const std::string names = some(in(of, {list}), static_cast<std::size_t>(n));
            out.add(rank, fmt::format("{} {}{}{}", n, what, names.empty() ? "" : ": ", names));
        }
    };
    const auto listed = [&](int rank, const json& list, const char* what) {
        if (list.is_array() && !list.empty()) {
            out.add(rank, fmt::format("{} {}: {}", list.size(), what, some(list, list.size())));
        }
    };
    counted(1, in(r, {"keys", "dead"}), "notes", "key(s) change nothing");
    listed(1, in(r, {"ordinary", "keys", "nothing"}), "key(s) change nothing");
    if (const auto n = whole(in(r, {"notes", "nothingChanged"})); n > 0) {
        out.add(1, fmt::format("{} of the notes changed nothing", n));
    }
    listed(2, in(r, {"hidden", "keys"}), "key(s) change something that can hardly be seen");
    listed(2, in(r, {"ordinary", "keys", "weakHoweverPlayed"}), "key(s) are weak however they are played");
    counted(2, in(r, {"ordinary", "knobs", "dead"}), "names", "knob(s) change nothing");
    if (const json& weak = in(r, {"keys", "weak"}); whole(in(weak, {"count"})) > 0) {
        json notes = json::array();
        for (const json& w : in(weak, {"worst"})) {
            notes.push_back(w.value("note", 0));
        }
        const auto n = static_cast<std::size_t>(whole(in(weak, {"count"})));
        out.add(3, fmt::format("{} key(s) are weak, the weakest first: {}", n, some(notes, n)));
    }
    if (const auto n = whole(in(r, {"notes", "weak"})); n > 0) {
        out.add(3, fmt::format("{} of the notes were weak", n));
    }
    if (const auto n = whole(in(r, {"flashing", "steps"})); n > 0) {
        out.add(3, fmt::format("the picture jumps in brightness {} time(s), by up to {} of 255", n, in(r, {"flashing", "largestStep"}).dump()));
    }
    if (const json& stops = in(r, {"motion", "hardStops"}); whole(in(stops, {"count"})) > 0) {
        json names = json::array();
        for (const json& s : in(stops, {"first"})) {
            names.push_back(s.value("target", std::string{}));
        }
        const auto n = static_cast<std::size_t>(whole(in(stops, {"count"})));
        out.add(4, fmt::format("{} value(s) stop dead: {}", n, some(names, n, 4)));
    }
    listed(4, in(r, {"ordinary", "keys", "onlyHard"}), "key(s) answer only a hard touch");
    listed(4, in(r, {"ordinary", "keys", "onlyHeld"}), "key(s) answer only when held");
    counted(4, in(r, {"keys", "silentSecondKey"}), "pairs", "pair(s) of keys where the second adds nothing");
    counted(5, in(r, {"keys", "sameAsNeighbour"}), "pairs", "pair(s) of neighbouring keys do the same");
    if (const json& why = in(r, {"partial", "why"}); why.is_string()) {
        out.add(1, "not all of it was played: " + why.get<std::string>());
    }
    counted(5, in(r, {"neverMoved"}), "targets", "value(s) with a route were never moved");
}

// What a list of findings, faults or messages says, one line each.
void listedProblems(const json& list, int rank, Problems& out) {
    if (!list.is_array()) {
        return;
    }
    for (const json& p : list) {
        if (p.is_string()) {
            out.add(rank, p.get<std::string>());
            continue;
        }
        if (!p.is_object()) {
            continue;
        }
        const std::string severity = p.value("severity", json()).is_string() ? p["severity"].get<std::string>() : std::string{};
        if (severity == "info") {
            continue;
        }
        std::string text;
        for (const char* key : {"message", "why", "error", "reason"}) {
            if (text.empty() && p.contains(key) && p[key].is_string()) {
                text = p[key].get<std::string>();
            }
        }
        for (const char* key : {"name", "pointer"}) {
            if (p.contains(key) && p[key].is_string()) {
                text = p[key].get<std::string>() + ": " + text;
                break;
            }
        }
        if (p.contains("line") && p["line"].is_number()) {
            text = fmt::format("line {}: {}", p["line"].dump(), text);
        }
        out.add(severity == "warning" ? std::max(rank, 4) : rank, text.empty() ? p.dump() : text);
    }
}

// What alike messages share: the text without its numbers, and without what is in brackets or quotes.
std::string shapeOf(const std::string& text) {
    std::string out;
    int round = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const auto letter = [&](std::size_t at) { return at < text.size() && std::isalnum(static_cast<unsigned char>(text[at])) != 0; };
        if (c == '\'' && !(i > 0 && letter(i - 1) && letter(i + 1))) { // not the one in "model's"
            quoted = !quoted;
        } else if (quoted) {
            continue;
        } else if (c == '(') {
            ++round;
        } else if (c == ')' && round > 0) {
            --round;
        } else if (round == 0 && std::isdigit(static_cast<unsigned char>(c)) == 0) {
            out += c;
        }
    }
    return out;
}

} // namespace

json alikeAsOne(const json& messages) {
    if (!messages.is_array()) {
        return messages;
    }
    struct Kind {
        std::size_t first, count;
    };
    std::map<std::string, std::size_t> known; // a shape -> its place in `kinds`
    std::vector<Kind> kinds;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const std::string shape = messages[i].is_string() ? shapeOf(messages[i].get_ref<const std::string&>()) : std::string{};
        const auto [it, fresh] = messages[i].is_string() ? known.try_emplace(shape, kinds.size()) : std::pair(known.end(), true);
        if (fresh) {
            kinds.push_back({i, 1});
        } else {
            ++kinds[it->second].count;
        }
    }
    json out = json::array();
    for (const Kind& k : kinds) {
        out.push_back(k.count == 1 ? messages[k.first]
                                   : json(fmt::format("{} like this: {}", k.count, messages[k.first].get_ref<const std::string&>())));
    }
    return out;
}

json jobVerdict(const json& record) {
    const std::string state = record.value("state", std::string{});
    const bool over = state == "succeeded" || state == "failed" || state == "cancelled";
    const json& result = in(record, {"result"});
    const json& rehearsal = in(result, {"rehearsal"});
    Problems problems;
    rehearsalProblems(rehearsal, problems);
    const std::size_t playing = problems.count();
    if (const json& error = in(record, {"error"}); error.is_object()) {
        const std::string recovery = error.value("recovery", std::string{});
        problems.add(0, error.value("message", std::string("it failed")) + (recovery.empty() ? "" : " (" + recovery + ")"));
    }
    if (in(result, {"shaderCheck", "passed"}) == json(false)) {
        listedProblems(in(result, {"shaderCheck", "diagnostics"}), 1, problems);
    }
    listedProblems(in(result, {"gpuErrors"}), 1, problems);
    for (const char* key : {"errors", "failed", "findings", "problems", "diagnostics"}) {
        listedProblems(in(result, {key}), 2, problems);
    }
    // What the scene warns of comes after everything about the playing.
    listedProblems(alikeAsOne(in(result, {"warnings"})), rehearsal.is_object() ? 6 : 3, problems);

    json numbers = json::object();
    const auto number = [&](const char* name, const json& value) {
        if (value.is_number()) {
            numbers[name] = value;
        }
    };
    number("frames", in(result, {"frames"}));
    number("framesWritten", in(result, {"framesWritten"}));
    number("seconds", in(result, {"timing", "totalSeconds"}));
    number("largestLightStep", in(result, {"lightSteps", "max"}));
    number("flashingPercent", in(result, {"lightRepeats", "share"}));
    number("notesPlayed", in(rehearsal, {"played", "notes"}));
    number("keysTested", in(rehearsal, {"keys", "tested"}));
    number("keysDead", in(rehearsal, {"keys", "dead", "count"}));
    number("keysWeak", in(rehearsal, {"keys", "weak", "count"}));
    number("routesJudged", in(rehearsal, {"judged"}));
    number("slowestFirstResponseMs", in(rehearsal, {"notes", "slowestFirstResponseMs"}));
    number("errors", in(result, {"counts", "error"}));
    number("warnings", in(result, {"counts", "warning"}));

    json verdict{{"jobRan", over ? json(state == "succeeded") : json(nullptr)}, {"problems", problems.take()}, {"numbers", std::move(numbers)}};
    if (rehearsal.is_object()) {
        verdict["problems"]["playing"] = playing;
        if (const json& not_ = in(rehearsal, {"notJudged"}); not_.is_array() && !not_.empty()) {
            verdict["notJudged"] = not_;
        }
        verdict["checked"] = fmt::format("{} note(s) over {} s, against {} route(s)", whole(in(rehearsal, {"played", "notes"})),
                                         in(rehearsal, {"played", "seconds"}).dump(), whole(in(rehearsal, {"judged"})));
    } else if (const json& size = in(result, {"size"}); size.is_object()) {
        verdict["checked"] = fmt::format("{} picture(s) of {} x {}", whole(in(result, {"frames"})), size.value("width", json()).dump(),
                                         size.value("height", json()).dump());
    }
    // A rehearsal's record lists the picture asked for, and its result the others too. The contact sheet shows the most.
    const json& listed = in(record, {"outputs"});
    const json& more = in(result, {"outputs"});
    const json& outputs = more.is_array() && (!listed.is_array() || more.size() > listed.size()) ? more : listed;
    const json& sheet = in(rehearsal, {"clip", "contactSheet"});
    json first = json::array();
    if (outputs.is_array()) {
        for (std::size_t i = 0; i < std::min(outputs.size(), kFiles); ++i) {
            json path = outputs[i].is_object() ? outputs[i].value("path", json()) : outputs[i];
            first.insert(path == sheet ? first.begin() : first.end(), std::move(path));
        }
    }
    verdict["files"] = json{{"count", outputs.is_array() ? outputs.size() : 0}, {"first", std::move(first)}};
    return verdict;
}

json agentJobAnswer(json envelope) {
    if (!envelope.is_object() || !envelope.value("success", false) || !envelope.contains("result") || !envelope["result"].is_object()) {
        return envelope;
    }
    json& record = envelope["result"];
    if (!record.contains("id") || !record.contains("state") || !record.contains("outputs")) {
        return envelope;
    }
    json verdict = jobVerdict(record);
    const json& problems = verdict["problems"];
    const std::string said = envelope.value("summary", std::string{});
    const auto worst = [&] { return problems["worst"][0].get<std::string>(); };
    const auto n = problems["count"].get<std::size_t>();
    if (problems.contains("playing") && verdict["jobRan"] == json(true)) {
        // The job ran: that says nothing yet about how it plays.
        const auto playing = problems["playing"].get<std::size_t>();
        envelope["summary"] =
            fmt::format("{}; the playing: {}{}", said,
                        playing > 0 ? fmt::format("{} finding(s), the worst: {}", playing, worst()) : std::string("nothing found wrong in what was judged"),
                        n > playing ? fmt::format("; and {} kind(s) of warning about the scene", n - playing) : std::string());
    } else if (n > 0) {
        envelope["summary"] = fmt::format("{}; {} problem(s), the worst: {}", said, n, worst());
    } else if (verdict["jobRan"] == json(true)) {
        envelope["summary"] = said + "; no problems reported";
    }
    // A render lists its files twice, in the record and in its result: once is enough.
    if (json& result = record["result"]; result.is_object() && result.contains("outputs") && result["outputs"] == record["outputs"]) {
        result.erase("outputs");
    }
    std::vector<json> leftOut;
    if (json& result = record["result"]; result.is_object() && result.contains("warnings") && result["warnings"].is_array()) {
        if (json kinds = alikeAsOne(result["warnings"]); kinds.size() < result["warnings"].size()) {
            leftOut.push_back(json{{"part", "/result/warnings"}, {"shown", kinds.size()}, {"of", result["warnings"].size()}});
            result["warnings"] = std::move(kinds);
        }
    }
    if (jsonCharacters(record) > kShort) {
        const auto shorten = [&](json& holder, const char* key, const std::string& place, std::size_t most) {
            if (holder.is_object() && holder.contains(key)) {
                holder[key] = firstPart(holder[key], most, place + "/" + key, leftOut);
            }
        };
        const auto few = [&](json& holder, const char* key, const std::string& place, std::size_t most) {
            if (holder.is_object() && holder.contains(key) && holder[key].is_array() && holder[key].size() > most) {
                json& list = holder[key];
                leftOut.push_back(json{{"part", place + "/" + key}, {"shown", most}, {"of", list.size()}});
                list.erase(list.begin() + static_cast<std::ptrdiff_t>(most), list.end());
            }
        };
        few(record, "outputs", "", kFiles);
        shorten(record, "request", "", 1'500);
        shorten(record, "provenance", "", 1'500);
        shorten(record, "trace", "", 500);
        shorten(record, "error", "", 5'000);
        json& result = record["result"];
        few(result, "frameHashes", "/result", 0); // every picture's hash: nothing to read
        few(result, "outputs", "/result", kFiles);
        if (result.is_object() && result.contains("rehearsal") && result["rehearsal"].is_object()) {
            json& rehearsal = result["rehearsal"];
            shorten(rehearsal, "details", "/result/rehearsal", 1'200);
            if (rehearsal.contains("loudest") && rehearsal["loudest"].is_object()) {
                shorten(rehearsal["loudest"], "values", "/result/rehearsal/loudest", 1'200);
            }
        }
        shorten(record, "result", "", 12'000);
    }
    if (!leftOut.empty()) {
        record["leftOut"] = onePerPart(leftOut);
        record["readMore"] = "session.read_answer {id: this job's id, part: a part from leftOut, offset}";
    }
    record["verdict"] = std::move(verdict);
    return envelope;
}

namespace {

std::string plain(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

// `j` with the keys `first` names first, each written by `write(key, value)`.
template <class Write>
std::string inOrder(const json& j, std::initializer_list<const char*> first, const Write& write) {
    std::string out = "{";
    const auto add = [&](const std::string& key, const json& value) {
        out += (out.size() > 1 ? "," : "") + plain(json(key)) + ":" + write(key, value);
    };
    for (const char* key : first) {
        if (const auto it = j.find(key); it != j.end()) {
            add(key, *it);
        }
    }
    for (const auto& [key, value] : j.items()) {
        if (std::find(first.begin(), first.end(), key) == first.end()) {
            add(key, value);
        }
    }
    return out + "}";
}

} // namespace

std::string agentJson(const json& envelope) {
    if (!in(envelope, {"result", "verdict"}).is_object()) {
        return plain(envelope);
    }
    const auto asIs = [](const std::string&, const json& value) { return plain(value); };
    const auto found = [&](const std::string& key, const json& value) {
        return key == "rehearsal" && value.is_object()
                   ? inOrder(value, {"keys", "ordinary", "notes", "hidden", "flashing", "motion", "partial", "notDrawn", "notJudged"}, asIs)
                   : plain(value);
    };
    const auto record = [&](const std::string& key, const json& value) {
        return key == "verdict" && value.is_object()  ? inOrder(value, {"jobRan", "problems", "notJudged", "checked"}, asIs)
               : key == "result" && value.is_object() ? inOrder(value, {"rehearsal", "errors", "findings", "warnings"}, found)
                                                      : plain(value);
    };
    return inOrder(envelope, {"success", "summary", "error", "warnings", "result"}, [&](const std::string& key, const json& value) {
        return key == "result" ? inOrder(value, {"verdict", "error", "result", "leftOut", "readMore", "outputs"}, record) : plain(value);
    });
}

} // namespace avgen::api
