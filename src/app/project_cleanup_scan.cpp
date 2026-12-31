#include "app/project_cleanup_scan.hpp"

#include "app/workspace_journal.hpp"
#include "assets/blend_links.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>

namespace avgen::app::cleanup {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr std::uintmax_t kLargestText = std::uintmax_t{256} << 20;

std::string str(const json& j, const char* key) {
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
double num(const json& j, const char* key) {
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}
const json& at(const json& j, const char* key) {
    static const json none;
    const auto it = j.is_object() ? j.find(key) : j.end();
    return j.is_object() && it != j.end() ? *it : none;
}

std::optional<std::int64_t> epochOf(const std::string& iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    // Every time Studio records is UTC (journalTime); one that is not is not guessed at.
    if (iso.size() < 20 || iso.back() != 'Z' || std::sscanf(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return std::nullopt;
    }
    const std::chrono::sys_days day = std::chrono::year(y) / std::chrono::month(static_cast<unsigned>(mo)) / std::chrono::day(static_cast<unsigned>(d));
    return std::chrono::duration_cast<std::chrono::seconds>(day.time_since_epoch()).count() + (h * 3600) + (mi * 60) + s;
}

std::optional<std::string> readText(const fs::path& file) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec || size > kLargestText) {
        return std::nullopt;
    }
    std::ifstream in(file, std::ios::binary);
    std::string text(static_cast<std::size_t>(size), '\0');
    if (!in || !in.read(text.data(), static_cast<std::streamsize>(size))) {
        return std::nullopt;
    }
    return text;
}

// The path a record gives for its output, relative to the project; empty when it is not inside it.
std::string outputPath(const std::string& recordDir, const std::string& written) {
    const fs::path p(written);
    if (written.empty() || p.is_absolute()) {
        return {};
    }
    const std::string out = (fs::path(recordDir) / p).lexically_normal().generic_string();
    return out.starts_with("..") || out == "." ? std::string{} : out;
}

bool studioRole(const std::string& role) { return !role.empty() && role != "person" && role.find(':') == std::string::npos; }

} // namespace

namespace {
// A request that ended and changed nothing, rendered nothing and gave no agent work.
bool madeNothing(const JournalState& journal, const JournalIteration& i) {
    if (!i.outcome || !i.outcome->changedTargets.empty() ||
        std::ranges::any_of(journal.delegations, [&](const JournalDelegation& d) { return d.iteration == i.id; })) {
        return false;
    }
    const nlohmann::json& affected = i.outcome->affected;
    if (affected.is_object() && affected.contains("jobs") && !affected.at("jobs").empty()) {
        return false;
    }
    for (const auto& [role, v] : i.outcome->byAgent.items()) {
        if (role != "avgen" && role != "orchestrator" && role != "assistant" && v.is_object() && v.value("toolCalls", 0) > 0) {
            return false;
        }
    }
    return true;
}
} // namespace

Result<Facts> scanProject(const fs::path& project, const std::vector<std::string>& openState, const StopFn& stop) {
    Facts facts;
    std::error_code ec;
    const auto stopped = [&] { return stop && stop(); };
    if (!fs::is_directory(project, ec)) {
        return fail("there is no project folder");
    }
    const auto problem = [&](std::string what) { facts.problems.push_back(std::move(what)); };

    // ---- the files
    std::map<std::string, std::int64_t> modified;
    for (fs::recursive_directory_iterator it(project, ec), end; it != end; it.increment(ec)) {
        if (ec) {
            break;
        }
        if (stopped()) {
            return fail("stopped");
        }
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) != 0) {
            continue; // gone since it was listed
        }
        if (S_ISDIR(st.st_mode)) {
            continue;
        }
        File f;
        f.path = it->path().lexically_relative(project).generic_string();
        f.bytes = static_cast<std::uint64_t>(st.st_size);
        f.modified = static_cast<std::int64_t>(st.st_mtime);
        f.plain = S_ISREG(st.st_mode) && st.st_nlink == 1;
        modified.emplace(f.path, f.modified);
        facts.files.push_back(std::move(f));
    }
    if (ec) {
        problem(fmt::format("a folder could not be read: {}", ec.message()));
        return facts;
    }
    std::sort(facts.files.begin(), facts.files.end(), [](const File& a, const File& b) { return a.path < b.path; });

    // ---- the journal
    const JournalState journal = [&] {
        Result<JournalState> r = readJournal(project / ".avgen" / "studio" / "journal.jsonl");
        if (!r) {
            problem("the project's history of requests could not be read");
            return JournalState{};
        }
        return std::move(*r);
    }();
    if (journal.report.skipped() > journal.report.orphanOutcomes) {
        problem("part of the project's history of requests could not be read");
    }
    std::map<std::string, int> numbers;
    for (const JournalIteration& i : journal.iterations) {
        const auto t = epochOf(i.at);
        if (!t) {
            problem("the project's history of requests has a round with no time");
            continue;
        }
        if (madeNothing(journal, i)) {
            // A question or a remark: Create gives it the number of the round to come, and what is on show is still the
            // round before's. As a round of its own it would make that one old.
            numbers[i.id] = facts.rounds.empty() ? 0 : facts.rounds.back().n;
            continue;
        }
        numbers[i.id] = i.n;
        facts.rounds.push_back({i.n, *t});
    }
    std::set<std::string> reviewJobs;
    for (const JournalReview& r : journal.reviews) {
        for (const JournalReviewJob& j : r.jobs) {
            reviewJobs.insert(j.job);
            if (const auto n = numbers.find(r.iteration); n != numbers.end() && !j.path.empty()) {
                facts.reviewPictures[n->second].push_back(fs::path(j.path).lexically_normal().generic_string());
            }
        }
    }
    for (const JournalNote& n : journal.notes) {
        if (n.status == "deleted") {
            continue;
        }
        if (!n.outputFile.empty()) {
            facts.marks.push_back({n.outputFile, n.outputFrame, n.outputClipTime, n.status == "open"});
        }
        if (!n.marked.empty()) {
            facts.marks.push_back({n.marked, std::nullopt, std::nullopt});
        }
    }
    std::map<std::string, int> delegations;
    for (const JournalDelegation& d : journal.delegations) {
        const auto n = numbers.find(d.iteration);
        const int round = n == numbers.end() ? 0 : n->second;
        delegations[delegationToolUseId(d)] = round;
        for (const JournalProduced& p : d.produced) {
            const std::string path = outputPath("", p.path);
            if (path.empty()) {
                continue;
            }
            Made m;
            m.path = path;
            m.bytes = p.bytes;
            m.sha256 = p.sha256;
            m.round = round;
            m.kind = MadeKind::AgentFile;
            m.byStudio = true;
            m.at = d.at;
            facts.made.push_back(std::move(m));
        }
    }

    // ---- the documents, the records and the scripts
    for (const File& f : facts.files) {
        if (stopped()) {
            return fail("stopped");
        }
        const std::string& p = f.path;
        const bool regular = fs::is_regular_file(fs::symlink_status(project / p, ec));
        const auto ends = [&](std::string_view e) { return p.ends_with(e); };
        const std::string dir = fs::path(p).parent_path().generic_string();
        if (!regular) {
            continue;
        }
        if (ends("avgen-render.json") && (p.ends_with(".avgen-render.json") || fs::path(p).filename() == "avgen-render.json")) {
            const auto text = readText(project / p);
            const json j = text ? json::parse(*text, nullptr, false) : json();
            const auto t = epochOf(str(j, "created"));
            if (!j.is_object() || !at(j, "outputs").is_array() || !t) {
                problem(fmt::format("a render's record could not be read: {}", p));
                continue;
            }
            const json& provenance = at(j, "provenance");
            const bool agent = str(at(at(provenance, "session"), "client"), "kind") == "studio-agent" &&
                               studioRole(str(at(provenance, "actor"), "role"));
            const json& request = at(j, "request");
            // A render of a recorded take is a picture of the person's own performance, whoever asked for it.
            const bool ofTake = !at(provenance, "take").is_null() || !at(request, "take").is_null();
            for (const json& o : at(j, "outputs")) {
                Made m;
                m.path = outputPath(dir, str(o, "path"));
                if (m.path.empty()) {
                    continue;
                }
                m.bytes = static_cast<std::uint64_t>(num(o, "bytes"));
                m.sha256 = str(o, "sha256");
                m.round = roundAt(facts.rounds, *t);
                const std::string e = fs::path(m.path).extension().string();
                m.kind = e == ".mp4" || e == ".mov" ? MadeKind::Clip : str(j, "kind") == "capture" ? MadeKind::Still : MadeKind::Frame;
                m.byStudio = !ofTake && ((agent && !at(request, "deliverFrames").is_boolean()) || reviewJobs.contains(str(j, "id")));
                m.at = str(j, "finished").empty() ? str(j, "created") : str(j, "finished");
                if (m.kind == MadeKind::Clip) {
                    // The frames that were drawn: a render that was stopped is shorter than what was asked for.
                    m.fps = num(request, "fps");
                    const json& frames = at(j, "frameHashes");
                    m.seconds = frames.is_array() && !frames.empty() && m.fps > 0.0 ? static_cast<double>(frames.size()) / m.fps
                                                                                  : num(request, "end") - num(request, "start");
                    m.pixels = static_cast<std::uint64_t>(std::max(0.0, num(request, "width")) * std::max(0.0, num(request, "height")));
                    const std::string tier = str(at(provenance, "render"), "tier").empty() ? str(request, "tier") : str(at(provenance, "render"), "tier");
                    m.final = tier != "realtime" && tier != "preview" && str(request, "view") != "draft";
                }
                m.record = p;
                facts.made.push_back(std::move(m));
            }
            continue;
        }
        if (p == ".avgen/studio/made.jsonl") {
            const auto text = readText(project / p);
            std::size_t from = 0;
            while (text && from < text->size()) {
                const std::size_t end = std::min(text->find('\n', from), text->size());
                const std::string_view line(text->data() + from, end - from);
                from = end + 1;
                if (line.empty()) {
                    continue;
                }
                const json j = json::parse(line, nullptr, false);
                const auto t = epochOf(str(j, "at"));
                if (!t || str(j, "path").empty()) {
                    problem("the list of files Studio made could not be read");
                    break;
                }
                Made m;
                m.path = outputPath("", str(j, "path"));
                m.bytes = static_cast<std::uint64_t>(num(j, "bytes"));
                m.sha256 = str(j, "sha256");
                m.round = roundAt(facts.rounds, *t);
                m.kind = MadeKind::Crop;
                m.byStudio = true;
                m.at = str(j, "at");
                facts.made.push_back(std::move(m));
            }
            if (!text) {
                problem("the list of files Studio made could not be read");
            }
            continue;
        }
        if (p == "assets/manifest.json") {
            const auto text = readText(project / p);
            const json j = text ? json::parse(*text, nullptr, false) : json();
            if (!at(j, "assets").is_array()) {
                problem("the project's asset list could not be read");
                continue;
            }
            for (const json& a : at(j, "assets")) {
                Import i;
                i.path = outputPath("", str(a, "path"));
                i.sha256 = str(a, "sha256");
                i.source = str(at(a, "source"), "file");
                const json& by = at(a, "importedBy");
                i.byStudio = studioRole(str(by, "role"));
                if (const auto d = delegations.find(str(by, "delegation")); d != delegations.end()) {
                    i.round = d->second;
                } else if (const auto m = modified.find(i.path); m != modified.end()) {
                    i.round = roundAt(facts.rounds, m->second);
                }
                if (!i.path.empty()) {
                    facts.imports.push_back(std::move(i));
                }
            }
            continue;
        }
        const bool top = dir.empty();
        const bool working = p.starts_with("art/") || p.starts_with("renders/") || p.starts_with("reports/");
        const bool own = p.starts_with(".avgen/") && !p.starts_with(".avgen/history/");
        const bool text = ends(".json") || ends(".wgsl") || ends(".gltf");
        if (!working && !own && text) {
            const auto body = readText(project / p);
            if (!body) {
                problem(fmt::format("a project file could not be read: {}", p));
                continue;
            }
            if (ends(".json") && (top || p.starts_with(".avgen/history/"))) {
                const json j = json::parse(*body, nullptr, false);
                if (j.is_discarded()) {
                    problem(fmt::format("a project file could not be read: {}", p));
                    continue;
                }
                if (at(j, "approved").is_array()) {
                    for (const json& a : at(j, "approved")) {
                        if (const std::string picture = str(a, "picture"); !picture.empty()) {
                            facts.approvedPictures.push_back(picture);
                        }
                        facts.approvedTexts.push_back(str(a, "thing") + "\n" + str(a, "words"));
                    }
                }
            }
            facts.documents.push_back({p, *body});
            continue;
        }
        if (p.starts_with("art/")) {
            if (ends(".py")) {
                if (auto body = readText(project / p)) {
                    facts.scripts.push_back({p, std::move(*body)});
                }
            } else if (ends(".json") || ends(".gltf") || (p.starts_with("art/src/") && ends(".osl"))) {
                // What a kept JSON names it reads from: a character's model, a hand-off's maps, a recipe's pictures.
                if (const auto body = readText(project / p)) {
                    facts.links[p] = fileNamesIn(*body);
                } else {
                    facts.unreadableSources.insert(p);
                }
            }
        }
    }
    for (const std::string& s : openState) {
        facts.documents.push_back({"", s});
    }
    return facts;
}

Result<Plan> planProject(const fs::path& project, Facts& facts, Level level, LinkCache& cache, const StopFn& stop) {
    std::map<std::string, const File*> files;
    for (const File& f : facts.files) {
        files.emplace(f.path, &f);
    }
    for (;;) {
        Plan plan = planCleanup(facts, level, stop);
        if (stop && stop()) {
            return fail("stopped");
        }
        if (!plan.refused.empty() || plan.unread.empty()) {
            return plan;
        }
        for (const std::string& p : plan.unread) {
            if (stop && stop()) {
                return fail("stopped");
            }
            const File& f = *files.at(p);
            LinkCache::Entry& e = cache.entries[p];
            if (e.bytes != f.bytes || e.modified != f.modified) {
                Result<std::vector<std::string>> names = f.plain ? assets::blendFileNames(project / p, stop) : Result<std::vector<std::string>>(fail("a link"));
                e = {f.bytes, f.modified, names.has_value(), names ? std::move(*names) : std::vector<std::string>{}};
            }
            if (stop && stop()) {
                cache.entries.erase(p); // half read
                return fail("stopped");
            }
            if (e.readable) {
                facts.links[p] = e.names;
            } else {
                facts.unreadableSources.insert(p);
            }
        }
    }
}

std::string planText(const Plan& plan) {
    std::string out;
    for (const Item& i : plan.items) {
        out += fmt::format("{}\t{}\t{}\t{}\n", actionName(i.action), i.bytes, i.reason, i.path);
    }
    return out;
}

} // namespace avgen::app::cleanup
