#include "app/workspace_journal.hpp"

#include "core/project_folder.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <ctime>
#include <fstream>
#include <sstream>
#include <system_error>

namespace avgen::app {

namespace {

std::string stringOr(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

int intOr(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? it->get<int>() : 0;
}

std::optional<std::uint64_t> u64(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) {
        return std::nullopt;
    }
    return it->get<std::uint64_t>();
}

} // namespace

std::filesystem::path journalPath(const std::filesystem::path& projectFolder) {
    if (projectFolder.empty()) {
        return {};
    }
    return projectFolder / ".avgen" / "studio" / "journal.jsonl";
}

int JournalState::lastNumber() const {
    int n = 0;
    for (const JournalIteration& it : iterations) {
        n = std::max(n, it.n);
    }
    return n;
}

const JournalIteration* JournalState::find(std::string_view id) const {
    for (const JournalIteration& it : iterations) {
        if (it.id == id) {
            return &it;
        }
    }
    return nullptr;
}

nlohmann::json iterationRecord(const JournalIteration& it) {
    nlohmann::json j = it.raw.is_object() ? it.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "iteration";
    j["id"] = it.id;
    j["n"] = it.n;
    if (!it.parent.empty()) {
        j["parent"] = it.parent;
    }
    j["request"] = it.request;
    if (!it.assistant.empty() && it.assistant != "claude") {
        j["assistant"] = it.assistant;
    }
    j["at"] = it.at;
    return j;
}

nlohmann::json outcomeRecord(const JournalOutcome& o) {
    nlohmann::json j = o.raw.is_object() ? o.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "outcome";
    j["iteration"] = o.iteration;
    j["state"] = o.state;
    j["summary"] = o.summary;
    if (!o.error.empty()) {
        j["error"] = o.error;
    }
    j["rolledBack"] = o.rolledBack;
    j["toolCalls"] = o.toolCalls;
    j["modelTurns"] = o.modelTurns;
    nlohmann::json txn = j.contains("transaction") && j["transaction"].is_object() ? j["transaction"]
                                                                                  : nlohmann::json::object();
    txn["changedTargets"] = o.changedTargets;
    if (o.affected.is_object()) {
        txn["affected"] = o.affected;
    }
    j["transaction"] = std::move(txn);
    if (o.tokensIn || o.tokensOut) {
        j["usage"] = {{"in", o.tokensIn.value_or(0)}, {"out", o.tokensOut.value_or(0)}};
    }
    if (!o.byAgent.is_null()) {
        j["byAgent"] = o.byAgent;
    }
    if (o.weeklyBefore || o.weeklyAfter) {
        nlohmann::json w = nlohmann::json::object();
        if (o.weeklyBefore) {
            w["before"] = *o.weeklyBefore;
        }
        if (o.weeklyAfter) {
            w["after"] = *o.weeklyAfter;
        }
        j["weekly"] = std::move(w);
    }
    j["at"] = o.at;
    return j;
}

nlohmann::json sessionRecord(const JournalSession& session) {
    nlohmann::json j{{"v", kJournalVersion}, {"type", "session"}, {"claudeSession", session.claudeSession}};
    if (!session.account.empty()) {
        j["account"] = session.account;
    }
    j["at"] = session.at;
    return j;
}

nlohmann::json geminiSessionRecord(const std::string& conversation, const std::string& at) {
    return {{"v", kJournalVersion}, {"type", "geminiSession"}, {"conversation", conversation}, {"at", at}};
}

nlohmann::json reviewSetRecord(const JournalReviewSet& set) {
    nlohmann::json moments = nlohmann::json::array();
    for (const JournalMoment& m : set.moments) {
        moments.push_back({{"name", m.name}, {"time", m.time}});
    }
    return {{"v", kJournalVersion}, {"type", "reviewset"}, {"enabled", set.enabled}, {"moments", std::move(moments)},
            {"at", set.at}};
}

nlohmann::json reviewRecord(const JournalReview& review) {
    nlohmann::json jobs = nlohmann::json::array();
    for (const JournalReviewJob& j : review.jobs) {
        nlohmann::json e{{"moment", j.moment}, {"time", j.time}, {"job", j.job}, {"path", j.path}};
        if (!j.error.empty()) {
            e["error"] = j.error;
        }
        jobs.push_back(std::move(e));
    }
    return {{"v", kJournalVersion}, {"type", "review"}, {"iteration", review.iteration}, {"jobs", std::move(jobs)},
            {"at", review.at}};
}

std::string journalHandover(const JournalState& journal, std::string_view assistant, std::size_t cap) {
    JournalState others;
    for (const JournalIteration& it : journal.iterations) {
        const std::string_view whose = it.assistant.empty() ? std::string_view("claude") : std::string_view(it.assistant);
        if (whose != assistant) {
            others.iterations.push_back(it);
        } else if (it.outcome && (it.outcome->state == "completed" || it.outcome->modelTurns > 0)) {
            others.iterations.clear(); // it was told of these then; one that never reached it was told nothing
        }
    }
    return others.iterations.empty() ? std::string{} : journalPrimer(others, cap);
}

std::string journalPrimer(const JournalState& journal, std::size_t cap) {
    std::vector<std::string> entries;
    for (const JournalIteration& it : journal.iterations) {
        std::string e = fmt::format("#{} request: {}\n", it.n, it.request);
        if (it.outcome) {
            const JournalOutcome& o = *it.outcome;
            e += fmt::format("   outcome: {}{}{}{}\n", o.state, o.rolledBack ? " (rolled back)" : "",
                             o.summary.empty() ? "" : " -- ", o.summary);
            if (!o.error.empty()) {
                e += fmt::format("   error: {}\n", o.error);
            }
            if (!o.changedTargets.empty()) {
                std::string changed;
                for (std::size_t i = 0; i < o.changedTargets.size() && i < 12; ++i) {
                    changed += (i == 0 ? "" : ", ") + o.changedTargets[i];
                }
                if (o.changedTargets.size() > 12) {
                    changed += fmt::format(" and {} more", o.changedTargets.size() - 12);
                }
                e += "   changed: " + changed + "\n";
            }
        } else {
            e += "   outcome: not recorded\n";
        }
        entries.push_back(std::move(e));
    }
    // Newest kept: walk back from the end while it fits.
    std::size_t used = 0;
    std::size_t first = entries.size();
    while (first > 0 && used + entries[first - 1].size() <= cap) {
        used += entries[first - 1].size();
        --first;
    }
    std::string out = first > 0 ? fmt::format("({} earlier request(s) omitted)\n", first) : std::string{};
    for (std::size_t i = first; i < entries.size(); ++i) {
        out += entries[i];
    }
    return out;
}

bool knownMessageRole(std::string_view role) { return role == "person" || role == "orchestrator" || role == "agent"; }

nlohmann::json messageRecord(const JournalMessage& m) {
    nlohmann::json j = m.raw.is_object() ? m.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "message";
    j["id"] = m.id;
    if (!m.iteration.empty()) {
        j["iteration"] = m.iteration;
    }
    j["role"] = m.role;
    if (m.role == "agent") {
        j["agent"] = m.agent;
        if (!m.delegation.empty()) {
            j["delegation"] = m.delegation;
        }
    }
    j["text"] = m.text;
    j["at"] = m.at;
    return j;
}

std::optional<JournalMessage> parseMessage(const nlohmann::json& j) {
    if (!j.is_object() || stringOr(j, "type") != "message") {
        return std::nullopt;
    }
    JournalMessage m;
    m.id = stringOr(j, "id");
    m.role = stringOr(j, "role");
    if (m.id.empty() || !knownMessageRole(m.role)) {
        return std::nullopt;
    }
    m.iteration = stringOr(j, "iteration");
    m.text = stringOr(j, "text");
    m.agent = stringOr(j, "agent");
    m.delegation = stringOr(j, "delegation");
    if (m.role == "agent" && m.agent.empty()) {
        return std::nullopt; // an agent's message must say whose
    }
    m.at = stringOr(j, "at");
    m.raw = j;
    return m;
}

bool knownDelegationState(std::string_view s) {
    return s == "running" || s == "completed" || s == "failed" || s == "stopped";
}

std::string delegationJournalId(std::string_view iteration, std::string_view toolUseId) {
    return fmt::format("{}/{}", iteration, toolUseId);
}

std::string delegationToolUseId(const JournalDelegation& d) {
    const std::string prefix = d.iteration + "/";
    return !d.iteration.empty() && d.id.starts_with(prefix) ? d.id.substr(prefix.size()) : d.id;
}

namespace {
double secondsOr(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}
} // namespace

nlohmann::json delegationRecord(const JournalDelegation& d) {
    nlohmann::json j = d.raw.is_object() ? d.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "delegation";
    j["id"] = d.id;
    j["iteration"] = d.iteration;
    j["agent"] = d.agent;
    j["description"] = d.description;
    j["state"] = d.state;
    j["startedAt"] = d.startedAt;
    j["endedAt"] = d.endedAt;
    j["toolCalls"] = d.toolCalls;
    j["tokens"] = d.tokens;
    nlohmann::json produced = nlohmann::json::array();
    for (const JournalProduced& p : d.produced) {
        produced.push_back({{"path", p.path}, {"bytes", p.bytes}, {"sha256", p.sha256}});
    }
    j["produced"] = std::move(produced);
    j["at"] = d.at;
    return j;
}

std::optional<JournalDelegation> parseDelegation(const nlohmann::json& j) {
    if (!j.is_object() || stringOr(j, "type") != "delegation") {
        return std::nullopt;
    }
    JournalDelegation d;
    d.id = stringOr(j, "id");
    d.agent = stringOr(j, "agent");
    d.state = stringOr(j, "state");
    if (d.id.empty() || d.agent.empty() || !knownDelegationState(d.state)) {
        return std::nullopt;
    }
    d.iteration = stringOr(j, "iteration");
    d.description = stringOr(j, "description");
    d.startedAt = secondsOr(j, "startedAt");
    d.endedAt = secondsOr(j, "endedAt");
    d.toolCalls = intOr(j, "toolCalls");
    d.tokens = u64(j, "tokens").value_or(0);
    if (const auto a = j.find("produced"); a != j.end() && a->is_array()) {
        for (const nlohmann::json& e : *a) {
            if (e.is_object() && !stringOr(e, "path").empty()) {
                d.produced.push_back({stringOr(e, "path"), u64(e, "bytes").value_or(0), stringOr(e, "sha256")});
            }
        }
    }
    d.at = stringOr(j, "at");
    d.raw = j;
    return d;
}

bool knownNoteKind(std::string_view kind) { return kind == "pin" || kind == "region" || kind == "time" || kind == "drawing"; }
bool knownNoteStatus(std::string_view s) { return s == "open" || s == "sent" || s == "resolved" || s == "deleted"; }

namespace {
std::optional<double> numberOpt(const nlohmann::json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) {
        return std::nullopt;
    }
    return it->get<double>();
}
double numberOr(const nlohmann::json& j, const char* key) { return numberOpt(j, key).value_or(0.0); }
} // namespace

nlohmann::json noteRecord(const JournalNote& n) {
    nlohmann::json j = n.raw.is_object() ? n.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "note";
    j["id"] = n.id;
    j["author"] = n.author;
    j["kind"] = n.kind;
    j["text"] = n.text;
    nlohmann::json a = nlohmann::json::object();
    a["source"] = n.source;
    if (n.kind != "time") {
        a["x"] = n.x;
        a["y"] = n.y;
        if (n.kind == "region") {
            a["x2"] = n.x2;
            a["y2"] = n.y2;
        }
    }
    if (n.world) {
        a["world"] = nlohmann::json::array({(*n.world)[0], (*n.world)[1], (*n.world)[2]});
    }
    if (n.time) {
        a["time"] = *n.time;
    }
    if (n.timeEnd) {
        a["timeEnd"] = *n.timeEnd;
    }
    if (!n.outputJob.empty() || !n.outputFile.empty()) {
        nlohmann::json o{{"job", n.outputJob}, {"file", n.outputFile}, {"sha256", n.outputSha}};
        if (n.outputCurrent) {
            o["current"] = *n.outputCurrent;
        }
        if (n.outputFrame) {
            o["frame"] = *n.outputFrame;
        }
        if (n.outputClipTime) {
            o["clipTime"] = *n.outputClipTime;
        }
        a["output"] = std::move(o);
    }
    j["anchor"] = std::move(a);
    j["node"] = n.node;
    if (n.kind == "drawing") {
        j["stroke"] = {{"shape", n.shape}, {"points", n.points}};
        if (!n.marked.empty()) {
            j["marked"] = n.marked;
        } else {
            j.erase("marked");
        }
    }
    if (!n.iteration.empty()) {
        j["iteration"] = n.iteration;
    }
    j["status"] = n.status;
    if (!n.sentIn.empty()) {
        j["sentIn"] = n.sentIn;
    } else {
        j.erase("sentIn");
    }
    if (!n.sentMessage.empty()) {
        j["sentMessage"] = n.sentMessage;
    } else {
        j.erase("sentMessage");
    }
    j["at"] = n.at;
    return j;
}

std::optional<JournalNote> parseNote(const nlohmann::json& j) {
    if (!j.is_object() || stringOr(j, "type") != "note") {
        return std::nullopt;
    }
    JournalNote n;
    n.id = stringOr(j, "id");
    n.kind = stringOr(j, "kind");
    if (n.id.empty() || !knownNoteKind(n.kind)) {
        return std::nullopt;
    }
    n.author = stringOr(j, "author");
    if (n.author.empty()) {
        n.author = "person";
    }
    n.text = stringOr(j, "text");
    if (const auto a = j.find("anchor"); a != j.end() && a->is_object()) {
        n.source = stringOr(*a, "source");
        n.x = numberOr(*a, "x");
        n.y = numberOr(*a, "y");
        n.x2 = numberOr(*a, "x2");
        n.y2 = numberOr(*a, "y2");
        if (const auto w = a->find("world"); w != a->end() && w->is_array() && w->size() == 3 && (*w)[0].is_number() &&
                                             (*w)[1].is_number() && (*w)[2].is_number()) {
            n.world = std::array<double, 3>{(*w)[0].get<double>(), (*w)[1].get<double>(), (*w)[2].get<double>()};
        }
        n.time = numberOpt(*a, "time");
        n.timeEnd = numberOpt(*a, "timeEnd");
        if (const auto o = a->find("output"); o != a->end() && o->is_object()) {
            n.outputJob = stringOr(*o, "job");
            n.outputFile = stringOr(*o, "file");
            n.outputSha = stringOr(*o, "sha256");
            if (const auto c = o->find("current"); c != o->end() && c->is_boolean()) {
                n.outputCurrent = c->get<bool>();
            }
            if (const auto f = o->find("frame"); f != o->end() && f->is_number_integer()) {
                n.outputFrame = f->get<std::int64_t>();
            }
            n.outputClipTime = numberOpt(*o, "clipTime");
        }
    }
    n.node = stringOr(j, "node");
    if (n.kind == "drawing") {
        if (const auto s = j.find("stroke"); s != j.end() && s->is_object()) {
            n.shape = stringOr(*s, "shape");
            if (const auto pts = s->find("points"); pts != s->end() && pts->is_array()) {
                for (const nlohmann::json& v : *pts) {
                    if (v.is_number()) {
                        n.points.push_back(v.get<float>());
                    }
                }
            }
        }
        if (n.shape != "arrow") {
            n.shape = "line";
        }
        if (n.points.size() < 2 || n.points.size() % 2 != 0) {
            return std::nullopt;
        }
        n.marked = stringOr(j, "marked");
    }
    n.iteration = stringOr(j, "iteration");
    n.status = stringOr(j, "status");
    if (!knownNoteStatus(n.status)) {
        n.status = "open";
    }
    n.sentIn = stringOr(j, "sentIn");
    n.sentMessage = stringOr(j, "sentMessage");
    n.at = stringOr(j, "at");
    n.raw = j;
    return n;
}

nlohmann::json decisionRecord(const JournalDecision& d) {
    nlohmann::json j = d.raw.is_object() ? d.raw : nlohmann::json::object();
    j["v"] = kJournalVersion;
    j["type"] = "decision";
    j["id"] = d.id;
    j["iteration"] = d.iteration;
    j["kind"] = d.kind;
    j["prompt"] = d.prompt;
    j["tool"] = d.tool;
    if (!d.agent.empty()) {
        j["agent"] = d.agent;
    }
    nlohmann::json options = nlohmann::json::array();
    for (const JournalDecisionOption& o : d.options) {
        options.push_back({{"id", o.id}, {"label", o.label}, {"destructive", o.destructive}});
    }
    j["options"] = std::move(options);
    j["default"] = d.defaultOption;
    j["answer"] = d.answer;
    j["answeredBy"] = d.answeredBy;
    j["applied"] = d.applied;
    j["note"] = d.note;
    j["at"] = d.at;
    return j;
}

std::optional<JournalDecision> parseDecision(const nlohmann::json& j) {
    if (!j.is_object() || stringOr(j, "type") != "decision") {
        return std::nullopt;
    }
    JournalDecision d;
    d.id = stringOr(j, "id");
    d.answer = stringOr(j, "answer");
    if (d.id.empty() || d.answer.empty()) {
        return std::nullopt;
    }
    d.iteration = stringOr(j, "iteration");
    d.kind = stringOr(j, "kind");
    d.prompt = stringOr(j, "prompt");
    d.tool = stringOr(j, "tool");
    d.agent = stringOr(j, "agent");
    if (const auto o = j.find("options"); o != j.end() && o->is_array()) {
        for (const nlohmann::json& e : *o) {
            if (e.is_object()) {
                d.options.push_back({stringOr(e, "id"), stringOr(e, "label"), e.value("destructive", false)});
            }
        }
    }
    d.defaultOption = stringOr(j, "default");
    d.answeredBy = stringOr(j, "answeredBy");
    d.applied = j.value("applied", false);
    d.note = stringOr(j, "note");
    d.at = stringOr(j, "at");
    d.raw = j;
    return d;
}

std::optional<JournalOutcome> parseOutcome(const nlohmann::json& j) {
    if (!j.is_object() || stringOr(j, "type") != "outcome") {
        return std::nullopt;
    }
    JournalOutcome o;
    o.iteration = stringOr(j, "iteration");
    o.state = stringOr(j, "state");
    if (o.iteration.empty() || o.state.empty()) {
        return std::nullopt;
    }
    o.summary = stringOr(j, "summary");
    o.error = stringOr(j, "error");
    if (const auto it = j.find("rolledBack"); it != j.end() && it->is_boolean()) {
        o.rolledBack = it->get<bool>();
    }
    o.toolCalls = intOr(j, "toolCalls");
    o.modelTurns = intOr(j, "modelTurns");
    if (const auto t = j.find("transaction"); t != j.end() && t->is_object()) {
        if (const auto c = t->find("changedTargets"); c != t->end() && c->is_array()) {
            for (const nlohmann::json& s : *c) {
                if (s.is_string()) {
                    o.changedTargets.push_back(s.get<std::string>());
                }
            }
        }
    }
    if (const auto t = j.find("transaction"); t != j.end() && t->is_object()) {
        if (const auto a = t->find("affected"); a != t->end() && a->is_object()) {
            o.affected = *a;
        }
    }
    if (const auto u = j.find("usage"); u != j.end() && u->is_object()) {
        o.tokensIn = u64(*u, "in");
        o.tokensOut = u64(*u, "out");
    }
    if (const auto b = j.find("byAgent"); b != j.end() && b->is_object()) {
        o.byAgent = *b;
    }
    if (const auto w = j.find("weekly"); w != j.end() && w->is_object()) {
        if (const auto b = w->find("before"); b != w->end() && b->is_number()) {
            o.weeklyBefore = b->get<double>();
        }
        if (const auto a = w->find("after"); a != w->end() && a->is_number()) {
            o.weeklyAfter = a->get<double>();
        }
    }
    o.at = stringOr(j, "at");
    o.raw = j;
    return o;
}

JournalState foldJournal(std::string_view text) {
    JournalState state;
    JournalReadReport& r = state.report;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        const bool terminated = end != std::string_view::npos;
        std::string_view line = text.substr(start, terminated ? end - start : std::string_view::npos);
        start = terminated ? end + 1 : text.size();
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }
        ++r.lines;
        const nlohmann::json j = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object()) {
            (terminated ? r.invalid : r.torn) += 1;
            continue;
        }
        const auto v = j.find("v");
        if (v == j.end() || !v->is_number_integer()) {
            ++r.invalid;
            continue;
        }
        if (v->get<int>() > kJournalVersion) {
            ++r.newerVersion;
            continue;
        }
        const std::string type = stringOr(j, "type");
        if (type == "iteration") {
            JournalIteration it;
            it.id = stringOr(j, "id");
            if (it.id.empty()) {
                ++r.invalid;
                continue;
            }
            it.n = intOr(j, "n");
            it.parent = stringOr(j, "parent");
            it.request = stringOr(j, "request");
            it.assistant = stringOr(j, "assistant");
            it.at = stringOr(j, "at");
            it.raw = j;
            auto existing = std::find_if(state.iterations.begin(), state.iterations.end(),
                                         [&](const JournalIteration& e) { return e.id == it.id; });
            if (existing != state.iterations.end()) {
                it.outcome = std::move(existing->outcome); // a later iteration record restates it; its outcome stays
                *existing = std::move(it);
            } else {
                state.iterations.push_back(std::move(it));
            }
            ++r.records;
        } else if (type == "session") {
            // U-20: the Claude Code conversation this project's assistant continues. The last one wins.
            JournalSession session;
            session.claudeSession = stringOr(j, "claudeSession");
            session.account = stringOr(j, "account");
            session.at = stringOr(j, "at");
            if (session.claudeSession.empty()) {
                ++r.invalid;
                continue;
            }
            state.session = std::move(session);
            ++r.records;
        } else if (type == "geminiSession") {
            if (const std::string id = stringOr(j, "conversation"); !id.empty()) {
                state.geminiSession = id;
                ++r.records;
            } else {
                ++r.invalid;
            }
        } else if (type == "outcome") {
            auto o = parseOutcome(j);
            if (!o) {
                ++r.invalid;
                continue;
            }
            auto owner = std::find_if(state.iterations.begin(), state.iterations.end(),
                                      [&](const JournalIteration& e) { return e.id == o->iteration; });
            if (owner == state.iterations.end()) {
                ++r.orphanOutcomes;
                continue;
            }
            owner->outcome = std::move(*o);
            ++r.records;
        } else if (type == "message") {
            auto m = parseMessage(j);
            if (!m) {
                ++r.invalid;
                continue;
            }
            auto existing = std::find_if(state.messages.begin(), state.messages.end(),
                                         [&](const JournalMessage& e) { return e.id == m->id; });
            if (existing != state.messages.end()) {
                *existing = std::move(*m);
            } else {
                state.messages.push_back(std::move(*m));
            }
            ++r.records;
        } else if (type == "reviewset") {
            JournalReviewSet set;
            if (const auto e = j.find("enabled"); e != j.end() && e->is_boolean()) {
                set.enabled = e->get<bool>();
            }
            if (const auto m = j.find("moments"); m != j.end() && m->is_array()) {
                for (const nlohmann::json& e : *m) {
                    if (e.is_object() && !stringOr(e, "name").empty() && e.contains("time") && e["time"].is_number()) {
                        set.moments.push_back({stringOr(e, "name"), e["time"].get<double>()});
                    }
                }
            }
            set.at = stringOr(j, "at");
            state.reviewSet = std::move(set);
            ++r.records;
        } else if (type == "review") {
            JournalReview review;
            review.iteration = stringOr(j, "iteration");
            if (review.iteration.empty()) {
                ++r.invalid;
                continue;
            }
            if (const auto a = j.find("jobs"); a != j.end() && a->is_array()) {
                for (const nlohmann::json& e : *a) {
                    if (!e.is_object()) {
                        continue;
                    }
                    JournalReviewJob rj;
                    rj.moment = stringOr(e, "moment");
                    rj.time = e.contains("time") && e["time"].is_number() ? e["time"].get<double>() : 0.0;
                    rj.job = stringOr(e, "job");
                    rj.path = stringOr(e, "path");
                    rj.error = stringOr(e, "error");
                    review.jobs.push_back(std::move(rj));
                }
            }
            review.at = stringOr(j, "at");
            auto existing = std::find_if(state.reviews.begin(), state.reviews.end(),
                                         [&](const JournalReview& e) { return e.iteration == review.iteration; });
            if (existing != state.reviews.end()) {
                *existing = std::move(review);
            } else {
                state.reviews.push_back(std::move(review));
            }
            ++r.records;
        } else if (type == "note") {
            auto n = parseNote(j);
            if (!n) {
                ++r.invalid;
                continue;
            }
            auto existing = std::find_if(state.notes.begin(), state.notes.end(),
                                         [&](const JournalNote& e) { return e.id == n->id; });
            if (existing != state.notes.end()) {
                *existing = std::move(*n);
            } else {
                state.notes.push_back(std::move(*n));
            }
            ++r.records;
        } else if (type == "delegation") {
            auto d = parseDelegation(j);
            if (!d) {
                ++r.invalid;
                continue;
            }
            auto existing = std::find_if(state.delegations.begin(), state.delegations.end(),
                                         [&](const JournalDelegation& e) { return e.id == d->id; });
            if (existing != state.delegations.end()) {
                *existing = std::move(*d);
            } else {
                state.delegations.push_back(std::move(*d));
            }
            ++r.records;
        } else if (type == "decision") {
            auto d = parseDecision(j);
            if (!d) {
                ++r.invalid;
                continue;
            }
            auto existing = std::find_if(state.decisions.begin(), state.decisions.end(),
                                         [&](const JournalDecision& e) { return e.id == d->id; });
            if (existing != state.decisions.end()) {
                *existing = std::move(*d);
            } else {
                state.decisions.push_back(std::move(*d));
            }
            ++r.records;
        } else {
            ++r.unknownType;
        }
    }
    return state;
}

Result<JournalState> readJournal(const std::filesystem::path& file) {
    std::error_code ec;
    if (file.empty() || !std::filesystem::exists(file, ec)) {
        return JournalState{};
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return fail("cannot read the journal '{}'", file.string());
    }
    std::ostringstream text;
    text << in.rdbuf();
    return foldJournal(text.str());
}

Result<void> appendJournalRecord(const std::filesystem::path& file, const nlohmann::json& record) {
    if (file.empty()) {
        return fail("no journal path");
    }
    if (const auto own = file.parent_path().parent_path(); own.filename() == ".avgen") { // <project>/.avgen/studio
        if (auto there = projectFolderThere(own.parent_path()); !there) {
            return there;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec) {
        return fail("cannot create '{}': {}", file.parent_path().string(), ec.message());
    }
    // A torn last line (a crash mid-write) must not swallow this record: end it first.
    bool needsNewline = false;
    if (std::filesystem::exists(file, ec) && std::filesystem::file_size(file, ec) > 0 && !ec) {
        std::ifstream in(file, std::ios::binary);
        in.seekg(-1, std::ios::end);
        char last = '\n';
        if (in.get(last)) {
            needsNewline = last != '\n';
        }
    }
    std::ofstream out(file, std::ios::binary | std::ios::app);
    if (!out) {
        return fail("cannot write the journal '{}'", file.string());
    }
    if (needsNewline) {
        out << '\n';
    }
    // Text from outside (a file name, a model's words) may hold bytes that are not UTF-8; a strict dump would throw out of
    // the frame (ADR-2600). They are written as U+FFFD instead, and the record is kept.
    out << record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    out.flush();
    if (!out) {
        return fail("writing the journal '{}' failed", file.string());
    }
    return {};
}

std::string journalTime(std::chrono::system_clock::time_point t) {
    const std::time_t secs = std::chrono::system_clock::to_time_t(t);
    std::tm utc{};
    gmtime_r(&secs, &utc);
    return fmt::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                       utc.tm_hour, utc.tm_min, utc.tm_sec);
}

std::string journalRunToken(std::chrono::system_clock::time_point started, long pid) {
    const std::time_t secs = std::chrono::system_clock::to_time_t(started);
    std::tm utc{};
    gmtime_r(&secs, &utc);
    return fmt::format("s-{:04}{:02}{:02}T{:02}{:02}{:02}Z-{}", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                       utc.tm_hour, utc.tm_min, utc.tm_sec, pid);
}

} // namespace avgen::app
