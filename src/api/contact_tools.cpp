// ADR-3233: the `contact.*` Session tools: what touched what, asked over a stretch of time and answered from a scan of
// the project (app/contact_scan.hpp) rather than from the frame on screen. So an answer does not depend on what has
// been played, and a scene needs nothing set up to be asked about.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/jobs.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "contact/plant_lean.hpp"
#include "contact/press.hpp"
#include "contact/rules.hpp"
#include "scene/composition.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;
using app::ContactScan;
using contact::Kind;
using contact::NameId;
using contact::Record;
using contact::State;
using contact::With;

namespace {

constexpr const char* kWhyScan = "copies the project and works through the whole piece on another thread";

ai::ToolAnnotations askAnn() {
    ai::ToolAnnotations a;
    a.readOnly = true;
    a.idempotent = true;
    a.requiresMainThread = true;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.requirements = {"composition"};
    return ai::withLive(a, ai::LiveShow::Paused, kWhyScan);
}

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = askAnn();
    tool.definition.since = kApiLevel;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

json anything(std::string description) { return json{{"description", std::move(description)}}; }

double rounded(double v, double to = 1000.0) { return std::round(v * to) / to; }
json point(const glm::vec3& p) { return json::array({rounded(p.x), rounded(p.y), rounded(p.z)}); }
std::string centimetres(double metres) { return fmt::format("{:.1f} cm", metres * 100.0); }

ToolResult refused(ToolErrorCode code, std::string message, std::string recovery, const char* field = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery),
                               field != nullptr ? json{{"field", field}} : json(nullptr));
}

std::string listed(const std::vector<std::string>& names, std::size_t most = 20) {
    std::vector<std::string> some(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(std::min(names.size(), most)));
    return fmt::format("{}{}", fmt::join(some, ", "), names.size() > most ? fmt::format(" and {} more", names.size() - most) : "");
}

// ---- when ------------------------------------------------------------------------------------

struct Range {
    double from = 0.0;
    double to = 0.0;
    std::string shot;
};

json rangeSchema() {
    return json{{"shot", schema::string("A shot of the sequence, by name: its whole length")},
                {"start", schema::number("Seconds; the start of the piece when omitted", 0.0)},
                {"end", schema::number("Seconds; the end of the piece when omitted", 0.0)}};
}

std::optional<ToolResult> readRange(const json& args, const app::Engine& engine, Range& out) {
    if (args.contains("shot")) {
        const std::string name = args.at("shot").get<std::string>();
        const seq::Shot* const shot = engine.sequence().shotNamed(name);
        if (shot == nullptr) {
            std::vector<std::string> names;
            for (const seq::Shot& s : engine.sequence().shots) {
                names.push_back(s.name);
            }
            return refused(ToolErrorCode::NotFound, fmt::format("there is no shot named '{}'", name),
                           names.empty() ? "this project has no shots: pass start and end, in seconds"
                                         : fmt::format("the shots are {}", listed(names)),
                           "shot");
        }
        out = {shot->startSeconds, shot->endSeconds(), name};
        return std::nullopt;
    }
    const double length = app::pieceSeconds(engine);
    out.from = args.value("start", 0.0);
    out.to = args.value("end", args.contains("at") ? std::max(length, args.at("at").get<double>()) : length);
    if (args.contains("at") && !args.contains("start") && !args.contains("end")) {
        out.from = 0.0;
    }
    if (out.to <= 0.0) {
        return refused(ToolErrorCode::InvalidArguments, "this project has no sound and no shots, so it has no end",
                       "pass end, in seconds", "end");
    }
    if (out.to < out.from) {
        return refused(ToolErrorCode::InvalidArguments, fmt::format("end ({}) is before start ({})", out.to, out.from),
                       "pass start and end in seconds, start first", "end");
    }
    constexpr double kMost = 4.0 * 3600.0;
    if (out.to > kMost) {
        return refused(ToolErrorCode::OutOfRange, "end is more than four hours in", "pass a shorter range", "end");
    }
    return std::nullopt;
}

json rangeJson(const Range& range) {
    json out = json::array({rounded(range.from), rounded(range.to)});
    return out;
}

// ---- the scan --------------------------------------------------------------------------------

json scanSummary(const ContactScan& scan);

// The current scan, or what to say instead: a scan is being made.
struct Asked {
    std::shared_ptr<const ContactScan> scan;
    std::optional<ToolResult> instead;
};

ToolResult scanning(const std::string& job) {
    return ToolResult::ok(json{{"state", "scanning"},
                               {"job", job},
                               {"next", fmt::format("job.wait with id {}, then ask this again: the answer is then immediate", job)}},
                          fmt::format("reading the whole piece as {}: wait for it, then ask again", job));
}

Asked ask(const Range& range, const char* tool, ai::ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    if (engine.composition() == nullptr) {
        return {nullptr, refused(ToolErrorCode::FailedPrecondition, "this project has no scene, so nothing in it can touch",
                                 "create a project with a scene, or open one that has a scene")};
    }
    const app::ContactScanKey key = app::contactScanKey(engine);
    const std::shared_ptr<app::ContactScans>& scans = engine.contactScans();
    const double seconds = std::max(app::pieceSeconds(engine), range.to);
    if (auto latest = scans->latest(); latest != nullptr && latest->key == key && latest->seconds + 1e-6 >= seconds) {
        return {std::move(latest), std::nullopt};
    }
    Session* const session = ctx.session();
    if (session == nullptr) {
        return {nullptr, refused(ToolErrorCode::FailedPrecondition, fmt::format("'{}' runs inside a session", tool),
                                 "call it through a session")};
    }
    if (const app::ContactScans::Running running = scans->running();
        !running.job.empty() && running.key == key && running.seconds + 1e-6 >= seconds) {
        if (const auto job = session->jobs().get(running.job); job && (job->state == JobState::Queued || job->state == JobState::Running)) {
            return {nullptr, scanning(running.job)};
        }
    }
    auto scratch = session->scratchDir();
    if (!scratch) {
        return {nullptr, ToolResult::failure(ToolErrorCode::Unavailable, scratch.error().message)};
    }
    static std::atomic<std::uint64_t> serial{0};
    const std::filesystem::path copy = *scratch / fmt::format("contacts_{}.json", serial.fetch_add(1));
    if (auto r = engine.writeProjectCopy(copy); !r) {
        return {nullptr, ToolResult::failure(ToolErrorCode::Unavailable, r.error().message)};
    }
    ToolResult started = startCpuJob(
        *session, tool, "contacts", json{{"seconds", seconds}, {"fps", key.fps}},
        [scans, copy, key, seconds](CpuJobContext& job) {
            CpuJobOutcome out;
            auto made = app::scanContacts(copy, key, seconds, [&job](double fraction) {
                job.progress(fraction, "reading the piece");
                return !job.cancelled();
            });
            std::error_code ec;
            std::filesystem::remove(copy, ec);
            scans->finish(job.id);
            if (!made) {
                out.error = ai::ToolError{ToolErrorCode::Unavailable, made.error().message,
                                          "project.validate says what does not load", nullptr};
            } else if (*made == nullptr) {
                out.error = ai::ToolError{ToolErrorCode::Cancelled, "the scan was cancelled", "ask again to start another", nullptr};
            } else {
                scans->put(*made);
                out.result = scanSummary(**made);
            }
            return out;
        });
    if (!started.success) {
        std::error_code ec;
        std::filesystem::remove(copy, ec);
        return {nullptr, std::move(started)};
    }
    const std::string id = started.value.at("job").get<std::string>();
    if (const auto job = session->jobs().get(id); job && (job->state == JobState::Queued || job->state == JobState::Running)) {
        scans->start({key, seconds, id});
    }
    return {nullptr, scanning(id)};
}

// ---- reading it ------------------------------------------------------------------------------

const ContactScan::Body* bodyNamed(const ContactScan& scan, const std::string& name) {
    for (const ContactScan::Body& b : scan.bodies) {
        if (b.name == name) {
            return &b;
        }
    }
    return nullptr;
}

std::vector<std::string> bodyNames(const ContactScan& scan) {
    std::vector<std::string> out;
    for (const ContactScan::Body& b : scan.bodies) {
        out.push_back(b.name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

ToolResult noSuchBody(const ContactScan& scan, const std::string& name, const char* field) {
    const std::vector<std::string> names = bodyNames(scan);
    return refused(ToolErrorCode::NotFound, fmt::format("nothing that moves is named '{}'", name),
                   names.empty() ? "nothing in this scene moves on its own: characters, entities and models moved by timeline tracks are what is followed"
                                 : fmt::format("what moves here: {}. A crowd's people are counted, not named", listed(names)),
                   field);
}

bool within(const Record& r, const Range& range) { return r.begin <= range.to && r.end >= range.from; }

json endOf(const Record& r) { return r.open() ? json(nullptr) : json(rounded(r.end)); }

float heightOf(const ContactScan& scan, NameId entity) {
    for (std::size_t i = 0; i < scan.log.path().size(); ++i) {
        if (scan.log.path()[i].entity == entity) {
            return scan.log.path()[i].height;
        }
    }
    return 1.7f;
}

const contact::DrawnFoot* drawnFor(const ContactScan& scan, std::size_t record) {
    return record < scan.drawn.size() && scan.drawn[record].measured ? &scan.drawn[record] : nullptr;
}

json contactJson(const ContactScan& scan, std::size_t index) {
    const Record& r = scan.log.records()[index];
    json out{{"id", scan.log.idOf(r)},
             {"kind", contact::kindName(r.kind)},
             {"with", contact::withName(r.with)},
             {"begin", rounded(r.begin)},
             {"end", endOf(r)},
             {"point", point(r.point)},
             {"intensity", rounded(r.intensity, 100.0)}};
    if (r.other != contact::kNoName) {
        out["other"] = scan.log.name(r.other);
    }
    if (r.surface != contact::kNoName) {
        out["surface"] = scan.log.name(r.surface);
    }
    if (r.instance >= 0) {
        out["instance"] = r.instance;
    }
    if (r.state != State::Touched) {
        out["state"] = contact::stateName(r.state);
        out["reason"] = contact::reasonName(r.reason);
        out["gap"] = rounded(r.gap);
    }
    return out;
}

// How a brushed plant leant: the most of it while it was touched, 0 upright and 1 flat, and when it stood again.
struct Lean {
    float most = 0.0f;
    double upright = 0.0;
    float height = 0.0f;
    float givesWay = 1.0f;
};

class Leans {
public:
    explicit Leans(const ContactScan& scan) : scan_(scan) {
        for (std::uint32_t p = 0; p < scan.plants.size(); ++p) {
            const contact::Plant& plant = scan.plants[p];
            byName_[{scan.plants.kind(plant).node, plant.instance}] = p;
        }
    }
    [[nodiscard]] Lean of(const Record& r) {
        Lean out;
        const auto it = byName_.find({scan_.log.name(r.other), r.instance});
        if (it == byName_.end()) {
            return out;
        }
        const contact::Plant& plant = scan_.plants[it->second];
        out.height = plant.height;
        out.givesWay = scan_.plants.kind(plant).givesWay;
        const float gives = contact::plantGive(plant.height) * out.givesWay;
        const double end = std::min(r.end, scan_.seconds);
        const auto& path = scan_.log.path();
        // The body's own samples, each at the moment it was there: the nearest of them leant on the plant the hardest.
        for (std::size_t i = firstAt(r.begin - 1.0); i < path.size() && path[i].at <= end; ++i) {
            if (path[i].entity == r.entity) {
                const contact::Press p = contact::pressFrom(path[i]);
                out.most = std::max(out.most, glm::length(contact::pushAt({&p, 1}, {plant.root.x, plant.root.z})) * gives);
            }
        }
        const auto& pushes = scan_.log.pushes();
        for (std::size_t i = 0; r.kind == Kind::Hand && i < pushes.size() && pushes[i].at <= end; ++i) { // ADR-3261
            const Record& of = scan_.log.records()[pushes[i].record];
            if (of.begin == r.begin && of.entity == r.entity && of.part == r.part) {
                out.most = std::max(out.most, glm::length(pushes[i].over) * gives);
            }
        }
        out.most = std::min(out.most, 1.0f);
        out.upright = end + contact::kSpringBackSeconds;
        return out;
    }

private:
    [[nodiscard]] std::size_t firstAt(double t) const {
        std::size_t lo = 0;
        std::size_t hi = scan_.log.path().size();
        while (lo < hi) {
            const std::size_t mid = (lo + hi) / 2;
            scan_.log.path()[mid].at < t ? lo = mid + 1 : hi = mid;
        }
        return lo;
    }
    const ContactScan& scan_;
    std::map<std::pair<std::string, std::int32_t>, std::uint32_t> byName_;
};
constexpr float kLeantAtAll = 0.02f; // under this nobody sees it

json crowdJson(const ContactScan& scan, const Range& range) {
    const contact::CrowdTotals totals = scan.crowd.between(range.from, range.to);
    std::map<std::string, std::size_t> kinds;
    for (const std::uint32_t p : totals.plants) {
        ++kinds[scan.plants.kind(scan.plants[p]).node];
    }
    return json{{"people", scan.crowd.people},
                {"footfalls", totals.footfalls},
                {"plants", totals.plants.size()},
                {"plantsByName", kinds},
                {"area", rounded(totals.area, 10.0)},
                {"detail", "A crowd's contacts are counted for whole seconds, not listed. The area is in square metres."}};
}

json entityRows(const ContactScan& scan, const Range& range) {
    struct Row {
        std::uint64_t feet = 0, landings = 0, bodies = 0, objects = 0, hands = 0, missed = 0;
        std::set<std::pair<NameId, std::int32_t>> plants;
        std::set<std::string> surfaces;
    };
    std::map<NameId, Row> rows;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (!within(r, range)) {
            continue;
        }
        Row& row = rows[r.entity];
        if (r.state != State::Touched) {
            ++row.missed;
            continue;
        }
        switch (r.kind) {
            case Kind::Foot: ++row.feet; break;
            case Kind::Hand: ++row.hands; break;
            case Kind::Landing: ++row.landings; break;
            case Kind::Object: ++row.objects; break;
            case Kind::Body:
                if (r.with != With::Plant) {
                    ++row.bodies;
                }
                break;
        }
        if (r.with == With::Plant) {
            row.plants.insert({r.other, r.instance});
        } else if (r.surface != contact::kNoName) {
            row.surfaces.insert(scan.log.name(r.surface));
        }
    }
    json out = json::array();
    for (const ContactScan::Body& body : scan.bodies) {
        const NameId id = scan.log.findName(body.name);
        const auto it = id != contact::kNoName ? rows.find(id) : rows.end();
        const Row row = it != rows.end() ? it->second : Row{};
        out.push_back(json{{"entity", body.name},
                           {"character", body.character},
                           {"parts", body.parts},
                           {"footfalls", row.feet},
                           {"landings", row.landings},
                           {"plants", row.plants.size()},
                           {"bumps", row.bodies},
                           {"nearMisses", row.missed},
                           {"surfaces", row.surfaces}});
    }
    return out;
}

json scanSummary(const ContactScan& scan) {
    const Range whole{0.0, scan.seconds, {}};
    json rows = entityRows(scan, whole);
    json out{{"seconds", rounded(scan.seconds)},
             {"fps", scan.key.fps},
             {"exact", scan.exact},
             {"contacts", scan.log.records().size()},
             {"entities", rows.size()},
             {"tookSeconds", rounded(scan.tookSeconds, 100.0)}};
    if (scan.crowd.people > 0) {
        out["crowd"] = crowdJson(scan, whole);
    }
    return out;
}

json head(const ContactScan& scan, const Range& range) {
    json out{{"range", rangeJson(range)}, {"source", "scan"}, {"fps", scan.key.fps}, {"exact", scan.exact}};
    if (scan.steers) {
        out["live"] = "This is what a render has. A live show can differ, because characters here find their own way: one may "
                      "touch something a moment earlier or later, or take another path and be metres away.";
    }
    if (!scan.exact) {
        out["inexact"] = "the piece is too heavy to work through from its start, so times and places are close and not exact";
    }
    return out;
}

// ---- contact.query ---------------------------------------------------------------------------

ToolResult query(const json& args, ai::ToolContext& ctx) {
    Range range;
    if (auto bad = readRange(args, ctx.engine(), range)) {
        return std::move(*bad);
    }
    std::optional<With> with;
    if (args.contains("with")) {
        std::string name = args.at("with").get<std::string>();
        With w = With::Ground;
        if (!contact::withFromName(name, w)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not something that is touched", name),
                           "with is ground, water, plant, character or object", "with");
        }
        with = w;
    }
    std::optional<Kind> kind;
    if (args.contains("kind")) {
        const std::string name = args.at("kind").get<std::string>();
        Kind k = Kind::Foot;
        if (!contact::kindFromName(name, k)) {
            return refused(ToolErrorCode::InvalidArguments, fmt::format("'{}' is not a kind of contact", name),
                           "kind is foot, hand, body, object or landing", "kind");
        }
        kind = k;
    }
    Asked asked = ask(range, "contact.query", ctx);
    if (asked.instead) {
        return std::move(*asked.instead);
    }
    const ContactScan& scan = *asked.scan;
    const std::string entity = args.value("entity", std::string{});
    const ContactScan::Body* const body = entity.empty() ? nullptr : bodyNamed(scan, entity);
    if (!entity.empty() && body == nullptr) {
        return noSuchBody(scan, entity, "entity");
    }
    const std::string part = args.value("part", std::string{});
    const std::string other = args.value("other", std::string{});
    const std::string surface = args.value("surface", std::string{});
    const std::string state = args.value("state", std::string("touched"));
    const auto offset = static_cast<std::size_t>(args.value("offset", std::int64_t{0}));
    const auto limit = static_cast<std::size_t>(args.value("limit", std::int64_t{40}));

    std::vector<std::size_t> found;
    std::map<std::string, std::size_t> kinds;
    std::size_t missed = 0;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        // What was touched has its say too: "contacts of the lantern" finds whoever bumped it.
        const bool about = entity.empty() || scan.log.name(r.entity) == entity || scan.log.name(r.other) == entity;
        if (!within(r, range) || !about || (!part.empty() && scan.log.name(r.part) != part) || (with && r.with != *with) ||
            (kind && r.kind != *kind) || (!other.empty() && scan.log.name(r.other) != other) ||
            (!surface.empty() && scan.log.name(r.surface) != surface)) {
            continue;
        }
        missed += r.state != State::Touched ? 1u : 0u;
        if ((state == "touched" && r.state != State::Touched) || (state == "missed" && r.state == State::Touched)) {
            continue;
        }
        found.push_back(i);
        ++kinds[contact::kindName(r.kind)];
    }
    json out = head(scan, range);
    out["total"] = found.size();
    out["summary"] = kinds;
    out["nearMisses"] = missed;
    json rows = json::array();
    for (std::size_t i = offset; i < std::min(found.size(), offset + limit); ++i) {
        rows.push_back(contactJson(scan, found[i]));
    }
    out["contacts"] = std::move(rows);
    if (offset + limit < found.size()) {
        out["nextOffset"] = offset + limit;
    }
    if (with == With::Plant) {
        std::map<std::string, std::set<std::int32_t>> plants;
        std::map<std::string, Lean> leant;
        Leans leans(scan);
        for (const std::size_t i : found) {
            const Record& r = scan.log.records()[i];
            plants[scan.log.name(r.other)].insert(r.instance);
            if (r.state == State::Touched) {
                const Lean lean = leans.of(r);
                Lean& most = leant[scan.log.name(r.other)];
                most.most = std::max(most.most, lean.most);
                most.upright = std::max(most.upright, lean.upright);
            }
        }
        json byName = json::array();
        for (const auto& [name, instances] : plants) {
            json row{{"node", name}, {"plants", instances.size()}, {"bend", rounded(leant[name].most, 100.0)}};
            if (leant[name].most >= kLeantAtAll) {
                row["uprightAt"] = rounded(leant[name].upright);
            }
            if (*instances.begin() >= 0) {
                std::vector<std::int32_t> some(instances.begin(), instances.end());
                some.resize(std::min<std::size_t>(some.size(), 100));
                row["instances"] = some;
            }
            byName.push_back(std::move(row));
        }
        out["plants"] = std::move(byName);
        out["plantsInScene"] = scan.plants.size();
    }
    if (scan.crowd.people > 0 && entity.empty()) {
        out["crowd"] = crowdJson(scan, range);
    }
    if (found.empty()) {
        std::string why;
        if (state != "missed" && missed > 0) {
            why = fmt::format("Nothing touched, but {} came close: ask with state 'missed', or contact.explain.", missed);
        } else if (with == With::Plant && scan.plants.size() == 0) {
            why = "Nothing in this scene is known as a plant. A model is one when its name or its material says so (fern, "
                  "bush, tree, grass), or when its node has the tag 'plant'.";
        } else if (!surface.empty()) {
            std::set<std::string> seen;
            for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
                if (const Record& r = scan.log.records()[i]; within(r, range) && r.surface != contact::kNoName) {
                    seen.insert(scan.log.name(r.surface));
                }
            }
            why = seen.empty() ? std::string("Nothing was touched in this range.")
                               : fmt::format("What was touched in this range is made of {}.", listed({seen.begin(), seen.end()}));
        } else if (body != nullptr && !body->character) {
            why = fmt::format("{} came down on nothing and passed through nothing in this range.", entity);
        } else if (body != nullptr) {
            why = body->parts.empty() ? fmt::format("{} has no joint named as a foot, so its steps are not known.", entity)
                                      : fmt::format("{} touched nothing of that kind in this range.", entity);
        } else {
            why = scan.bodies.empty() ? "Nothing in this scene moves on its own." : "Nothing of that kind happened in this range.";
        }
        out["why"] = why;
    }
    const std::string summary = found.empty() ? out["why"].get<std::string>() : fmt::format("{} contact(s)", found.size());
    return ToolResult::ok(std::move(out), summary);
}

// ---- contact.explain -------------------------------------------------------------------------

json lastAndNext(const ContactScan& scan, NameId entity, NameId part, double at) {
    std::optional<std::size_t> last;
    std::optional<std::size_t> next;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (r.entity != entity || r.part != part || r.state != State::Touched) {
            continue;
        }
        if (r.end < at && (!last || r.end > scan.log.records()[*last].end)) {
            last = i;
        }
        if (r.begin > at && (!next || r.begin < scan.log.records()[*next].begin)) {
            next = i;
        }
    }
    const auto brief = [&](std::optional<std::size_t> i) {
        if (!i) {
            return json(nullptr);
        }
        const Record& r = scan.log.records()[*i];
        return json{{"id", scan.log.idOf(r)}, {"begin", rounded(r.begin)}, {"end", endOf(r)}};
    };
    return json{{"lastContact", brief(last)}, {"nextContact", brief(next)}};
}

ToolResult explainFoot(const ContactScan& scan, const Range& range, const std::string& entity, const std::string& part, double at) {
    json out = head(scan, range);
    out.erase("range");
    out["entity"] = entity;
    out["part"] = part;
    out["at"] = rounded(at);
    const NameId who = scan.log.findName(entity);
    const NameId which = scan.log.findName(part);
    std::optional<std::size_t> found;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (r.entity == who && r.part == which && r.kind == Kind::Foot && r.begin <= at && r.end >= at) {
            found = i;
        }
    }
    out.update(lastAndNext(scan, who, which, at));
    if (!found) {
        const json& last = out["lastContact"];
        const json& next = out["nextContact"];
        std::string detail = "The foot is in the air";
        if (last.is_null() && next.is_null()) {
            const bool any = [&] {
                for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
                    if (scan.log.records()[i].entity == who && scan.log.records()[i].part == which) {
                        return true;
                    }
                }
                return false;
            }();
            detail = any ? "No step of this foot reaches the ground in this piece"
                         : "The clips this character plays never put this foot down, or none is playing";
        } else {
            if (!last.is_null()) {
                detail += fmt::format(": it left the ground at {} s", last["end"].get<double>());
            }
            if (!next.is_null()) {
                detail += fmt::format("{} comes down at {} s", last.is_null() ? ": it" : " and", next["begin"].get<double>());
            }
        }
        out["answer"] = "no";
        out["state"] = "in_the_air";
        out["detail"] = detail + ".";
        return ToolResult::ok(std::move(out), detail);
    }
    const Record& r = scan.log.records()[*found];
    const contact::DrawnFoot* const drawn = drawnFor(scan, *found);
    const float tolerance = std::max(0.02f, 0.02f * heightOf(scan, who));
    const float gap = drawn != nullptr ? drawn->gap : r.gap;
    out["contact"] = contactJson(scan, *found);
    out["gap"] = rounded(gap);
    out["tolerance"] = rounded(tolerance);
    std::string detail;
    if (r.state == State::NearMiss && r.reason == contact::Reason::NoGround) {
        out.erase("gap");
        out["answer"] = "no";
        out["state"] = "near_miss";
        out["reason"] = contact::reasonName(r.reason);
        detail = fmt::format("The clip puts this foot down at {:.2f} s, but there is no ground within {} below it.", r.begin, centimetres(r.gap));
        out["suggest"] = "Move the character onto the ground, or give the scene ground under it.";
    } else if (r.state == State::NearMiss) {
        out["answer"] = "no";
        out["state"] = "near_miss";
        out["reason"] = contact::reasonName(r.reason);
        detail = fmt::format("The clip puts this foot down from {:.2f} s, {} above the {}.", r.begin, centimetres(r.gap), scan.log.name(r.surface));
        out["suggest"] = "Lower the character, or have its feet follow the ground.";
    } else if (drawn != nullptr && drawn->gap > tolerance) {
        out["answer"] = "no";
        out["state"] = "near_miss";
        out["reason"] = drawn->fullReach ? contact::reasonName(contact::Reason::LegAtFullReach) : contact::reasonName(contact::Reason::AboveGround);
        detail = fmt::format("The clip puts this foot down from {:.2f} s, but it is drawn {} above the {}{}.", r.begin,
                             centimetres(drawn->gap), scan.log.name(r.surface), drawn->fullReach ? ", with the leg at full reach" : "");
        out["suggest"] = "Lower the body a little on this ground, or slow the character down on the slope.";
    } else {
        out["answer"] = "yes";
        out["state"] = "touched";
        detail = fmt::format("On the {} from {:.2f} s{}.", scan.log.name(r.surface), r.begin,
                             r.open() ? std::string(" to the end") : fmt::format(" to {:.2f} s", r.end));
        if (drawn != nullptr && drawn->gap < -tolerance) {
            detail += fmt::format(" It is drawn {} into it.", centimetres(-drawn->gap));
        }
    }
    out["detail"] = detail;
    return ToolResult::ok(std::move(out), detail);
}

struct Nearest {
    double at = 0.0;
    float gap = std::numeric_limits<float>::max();
    glm::vec3 where{0.0f};
};

// How near `who`'s body came to a target in the range. The path is a sample every quarter of a metre, so this is a
// distance to within a hand's breadth, which is what "it walked past, a metre away" needs.
std::optional<Nearest> nearestTo(const ContactScan& scan, const Range& range, NameId who, const std::string& target) {
    std::vector<const contact::PathSample*> mine;
    std::vector<const contact::PathSample*> theirs;
    const NameId them = scan.log.findName(target);
    const auto& path = scan.log.path();
    const contact::PathSample* before = nullptr; // where it stood as the range opened
    const contact::PathSample* beforeThem = nullptr;
    for (std::size_t i = 0; i < path.size(); ++i) {
        const contact::PathSample& s = path[i];
        if (s.at > range.to) {
            break;
        }
        if (s.entity == who) {
            s.at < range.from ? void(before = &s) : mine.push_back(&s);
        } else if (them != contact::kNoName && s.entity == them) {
            s.at < range.from ? void(beforeThem = &s) : theirs.push_back(&s);
        }
    }
    if (before != nullptr) {
        mine.insert(mine.begin(), before);
    }
    if (beforeThem != nullptr) {
        theirs.insert(theirs.begin(), beforeThem);
    }
    Nearest best;
    bool any = false;
    const auto consider = [&](const contact::PathSample& s, const glm::vec3& at, float radius) {
        const float gap = glm::length(glm::vec2(s.position.x - at.x, s.position.z - at.z)) - s.radius - radius;
        any = true;
        if (gap < best.gap) {
            best = {std::max(s.at, range.from), gap, at};
        }
    };
    for (const contact::PathSample* s : mine) {
        for (std::uint32_t p = 0; p < scan.plants.size(); ++p) {
            if (const contact::Plant& plant = scan.plants[p]; scan.plants.kind(plant).node == target) {
                consider(*s, plant.root, plant.radius);
            }
        }
    }
    // Two that move: each sample of one against where the other last was.
    std::size_t j = 0;
    for (const contact::PathSample* s : mine) {
        while (j + 1 < theirs.size() && theirs[j + 1]->at <= s->at) {
            ++j;
        }
        if (!theirs.empty()) {
            consider(*s, theirs[j]->position, theirs[j]->radius);
        }
    }
    std::size_t i = 0;
    for (const contact::PathSample* s : theirs) {
        while (i + 1 < mine.size() && mine[i + 1]->at <= s->at) {
            ++i;
        }
        if (!mine.empty()) {
            consider(*s, mine[i]->position, mine[i]->radius);
        }
    }
    return any ? std::optional<Nearest>(best) : std::nullopt;
}

// A hand somebody planned a contact for (ADR-3284), in a sentence.
std::string plannedSentence(const ContactScan& scan, const Record& r) {
    const std::string& other = scan.log.name(r.other);
    const std::string& part = scan.log.name(r.part);
    if (r.with != With::Character) { // ADR-3250
        const std::string other = r.instance >= 0 ? fmt::format("{} (copy {})", scan.log.name(r.other), r.instance) : scan.log.name(r.other);
        switch (r.reason) {
        case contact::Reason::NotThere:
            return fmt::format("Its {} was to meet {} at {:.2f} s, but that is not in the scene then.", part, other, r.begin);
        case contact::Reason::OutOfReach:
            return fmt::format("Its {} was to meet {} at {:.2f} s and stopped {} from its surface.", part, other, r.begin, centimetres(r.gap));
        case contact::Reason::NotMeasured:
            return fmt::format("Its {} was to meet {} at {:.2f} s, but how near it came is not known: either it is not drawing its performance exactly as made "
                               "then, or {} has no surface to measure.", part, other, r.begin, other);
        default:
            return r.gap < 0.0f ? fmt::format("Its {} meets {} from {:.2f} s, {} into its surface.", part, other, r.begin, centimetres(-r.gap))
                                : fmt::format("Its {} meets {} from {:.2f} s, {} from its surface.", part, other, r.begin, centimetres(r.gap));
        }
    }
    switch (r.reason) {
    case contact::Reason::NotThere:
        return fmt::format("Its {} was to meet {} at {:.2f} s, but one of the two is not in the scene then.", part, other, r.begin);
    case contact::Reason::OutOfReach:
        return fmt::format("Its {} was to meet {} at {:.2f} s and stopped {} away.", part, other, r.begin, centimetres(r.gap));
    case contact::Reason::NotMeasured:
        return fmt::format("Its {} was to meet {} at {:.2f} s, but one of the two is not drawing its performance exactly as made then, so whether "
                           "they met is not known.", part, other, r.begin);
    default:
        return fmt::format("Its {} meets {} from {:.2f} s, {} apart.", part, other, r.begin, centimetres(r.gap));
    }
}

// What became of the thing, when the hand was to take it along (ADR-3254): added to an answer about that touch.
void addCarry(const ContactScan& scan, const Record& r, json& out, std::string& detail) {
    using Down = scene::Composition::CarryReport::Down;
    const auto it = std::find_if(scan.carries.begin(), scan.carries.end(), [&](const auto& c) {
        return c.from == r.begin && c.entity == scan.log.name(r.entity) && c.part == scan.log.name(r.part) && c.thing == scan.log.name(r.other);
    });
    if (it == scan.carries.end()) {
        return;
    }
    json carry{{"carried", it->carried}, {"from", rounded(it->from)}, {"to", rounded(it->to)}};
    if (!it->carried) {
        carry["why"] = it->why;
        detail += fmt::format(" It does not carry it: {}.", it->why);
    } else {
        detail += fmt::format(" It carries it until {:.2f} s", it->to);
        if (it->flight.asked) { // ADR-3255
            const auto& f = it->flight;
            const auto place = [](const glm::vec3& p) { return json::array({rounded(p.x), rounded(p.y), rounded(p.z)}); };
            json release{{"flies", f.flies}};
            if (!f.flies) {
                release["why"] = f.why;
                detail += fmt::format(" and leaves it where it is then: {}", f.why);
            } else {
                detail += " and lets it go";
                if (f.passesAt) {
                    release["passes"] = rounded(*f.passesAt);
                }
                if (f.lands) {
                    release["lands"] = {{"at", rounded(f.landsAt)}, {"place", place(f.landsOn)}, {"on", f.ground}};
                    detail += fmt::format("; it meets {} at {:.2f} s", f.ground, f.landsAt);
                }
                if (f.missed) {
                    release["missed"] = rounded(*f.missed, 1000.0);
                }
                release["taken"] = f.taken;
                if (!f.taken) {
                    release["rests"] = {{"at", rounded(f.rests)}, {"place", place(f.place)}};
                    detail += fmt::format(" and lies still from {:.2f} s", f.rests);
                }
            }
            carry["release"] = std::move(release);
        } else if (it->below) {
            const char* const how = it->down == Down::InTheAir ? "in the air" : it->down == Down::InTheGround ? "in the ground" : "rests";
            carry["letGo"] = {{"lies", how}, {"gap", rounded(*it->below, 1000.0)}, {"on", it->ground}};
            detail += it->down == Down::InTheAir      ? fmt::format(" and leaves it {} above {}", centimetres(*it->below), it->ground)
                      : it->down == Down::InTheGround ? fmt::format(" and leaves it {} inside {}", centimetres(-*it->below), it->ground)
                                                      : fmt::format(" and sets it down on {}", it->ground);
        }
        detail += ".";
        if (!it->notes.empty()) {
            carry["notes"] = it->notes;
            for (const std::string& note : it->notes) {
                detail += fmt::format(" Note: {}.", note);
            }
        }
    }
    out["carry"] = std::move(carry);
}

// What to do about one that failed.
std::string plannedAdvice(const Record& r) {
    if (r.with != With::Character) {
        switch (r.reason) {
        case contact::Reason::NotThere: return "show it at that second, and check that the contact names a node of the scene or a layer of its plants";
        case contact::Reason::OutOfReach:
            if (r.kind == Kind::Body) { // hips and spine are bones deep inside the body
                return fmt::format("if the body is seen to rest on it, the contact is measured from the bone and not from the skin: give it a `point`, the skin's place in "
                                   "the joint's own space. If not, move the character or the thing: the nearest of the surface is at [{:.2f}, {:.2f}, {:.2f}]", r.point.x,
                                   r.point.y, r.point.z);
            }
            return fmt::format("move the character or the thing: the nearest of the surface is at [{:.2f}, {:.2f}, {:.2f}] and has to come {} nearer to the hand", r.point.x,
                               r.point.y, r.point.z, centimetres(r.gap));
        case contact::Reason::NotMeasured: return "let the cue play with adjust final, blended in before the contact; a character is named by its actor, not by its node";
        default: return {};
        }
    }
    switch (r.reason) {
    case contact::Reason::NotThere: return "show both characters at that second, and check that the contact names the other by the id of its sequence actor";
    case contact::Reason::OutOfReach: return "place both with performance.actor from the same position, heading, start and speed";
    case contact::Reason::NotMeasured: return "let both cues play with adjust final, blended in before the contact";
    default: return {};
    }
}

ToolResult explainTarget(const ContactScan& scan, const Range& range, const std::string& entity, const std::string& part,
                         const std::string& target) {
    json out = head(scan, range);
    out["entity"] = entity;
    out["target"] = target;
    const NameId who = scan.log.findName(entity);
    json contacts = json::array();
    std::size_t total = 0;
    std::set<std::string> parts;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        const bool forward = r.entity == who && scan.log.name(r.other) == target;
        const bool back = r.other == who && scan.log.name(r.entity) == target;
        if (!within(r, range) || r.state != State::Touched || (!forward && !back)) {
            continue;
        }
        if (forward && !part.empty() && scan.log.name(r.part) != part) {
            parts.insert(scan.log.name(r.part));
            continue;
        }
        if (++total <= 10) {
            contacts.push_back(contactJson(scan, i));
        }
    }
    if (total > 0) {
        out["answer"] = "touched";
        out["total"] = total;
        out["contacts"] = std::move(contacts);
        std::string detail = fmt::format("{} touched {} {} time(s).", entity, target, total);
        for (std::size_t i = 0; i < scan.log.records().size(); ++i) { // the first it was to carry
            const Record& r = scan.log.records()[i];
            if (r.origin == contact::Origin::Authored && r.state == State::Touched && within(r, range) && r.entity == who && scan.log.name(r.other) == target &&
                (part.empty() || scan.log.name(r.part) == part) && !out.contains("carry")) {
                addCarry(scan, r, out, detail);
            }
        }
        out["detail"] = detail;
        return ToolResult::ok(std::move(out), detail);
    }
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (r.origin == contact::Origin::Authored && r.state != State::Touched && within(r, range) && r.entity == who &&
            scan.log.name(r.other) == target && (part.empty() || scan.log.name(r.part) == part)) {
            std::string detail = plannedSentence(scan, r);
            addCarry(scan, r, out, detail);
            out["answer"] = "attempted";
            out["reason"] = contact::reasonName(r.reason);
            out["contact"] = contactJson(scan, i);
            out["detail"] = detail;
            out["suggest"] = plannedAdvice(r);
            return ToolResult::ok(std::move(out), detail);
        }
    }
    std::string detail;
    if (!part.empty() && part.find("hand") != std::string::npos) {
        out["answer"] = "not attempted";
        detail = fmt::format("Nothing asked this hand to reach {}.", target);
    } else {
        out["answer"] = "not touched";
        detail = fmt::format("{} never touched {} in this range.", entity, target);
    }
    if (!parts.empty()) {
        out["touchedWith"] = parts;
        detail += fmt::format(" Its {} did.", listed({parts.begin(), parts.end()}));
    }
    if (const auto near = nearestTo(scan, range, who, target)) {
        out["nearest"] = json{{"at", rounded(near->at)}, {"gap", rounded(std::max(near->gap, 0.0f), 100.0)}, {"point", point(near->where)}};
        detail += fmt::format(" Its body came within {:.2f} m of it, at {:.1f} s.", std::max(near->gap, 0.0f), near->at);
    }
    out["detail"] = detail;
    return ToolResult::ok(std::move(out), detail);
}

bool knownTarget(const ContactScan& scan, const app::Engine& engine, const std::string& name) {
    if (bodyNamed(scan, name) != nullptr || scan.log.findName(name) != contact::kNoName) {
        return true;
    }
    for (const contact::PlantField::Kind& k : scan.plants.kinds()) {
        if (k.node == name) {
            return true;
        }
    }
    return engine.composition()->findNode(name) != nullptr;
}

ToolResult explain(const json& args, ai::ToolContext& ctx) {
    const std::string entity = args.at("entity").get<std::string>();
    const std::string part = args.value("part", std::string{});
    const std::string target = args.value("target", std::string{});
    if (!args.contains("at") && target.empty()) {
        return refused(ToolErrorCode::InvalidArguments, "nothing to explain yet",
                       "pass 'at' (a second) for what was touching then, or 'target' for whether something was reached", "at");
    }
    Range range;
    if (auto bad = readRange(args, ctx.engine(), range)) {
        return std::move(*bad);
    }
    Asked asked = ask(range, "contact.explain", ctx);
    if (asked.instead) {
        return std::move(*asked.instead);
    }
    const ContactScan& scan = *asked.scan;
    const ContactScan::Body* const body = bodyNamed(scan, entity);
    if (body == nullptr) {
        return noSuchBody(scan, entity, "entity");
    }
    if (!target.empty()) {
        if (!knownTarget(scan, ctx.engine(), target)) {
            return refused(ToolErrorCode::NotFound, fmt::format("nothing here is named '{}'", target),
                           "target is a node or an entity of the scene, as scene.get_summary lists them", "target");
        }
        if (args.contains("at")) {
            const double at = args.at("at").get<double>();
            range = {at, at, {}};
        }
        return explainTarget(scan, range, entity, part, target);
    }
    const double at = args.at("at").get<double>();
    if (!part.empty()) {
        if (std::find(body->parts.begin(), body->parts.end(), part) != body->parts.end()) {
            return explainFoot(scan, range, entity, part, at);
        }
        const NameId hand = scan.log.findName(part);
        const NameId owner = scan.log.findName(entity);
        bool planned = false;
        for (std::size_t i = 0; hand != contact::kNoName && i < scan.log.records().size(); ++i) {
            const Record& r = scan.log.records()[i];
            if (r.entity != owner || r.part != hand || r.origin != contact::Origin::Authored) {
                continue;
            }
            planned = true;
            if (r.begin <= at && r.end >= at) {
                std::string detail = plannedSentence(scan, r);
                json out{{"answer", r.state == State::Touched ? "yes" : "no"}, {"entity", entity}, {"part", part}, {"at", rounded(at)},
                         {"contact", contactJson(scan, i)}};
                addCarry(scan, r, out, detail);
                out["detail"] = detail;
                if (r.state != State::Touched) {
                    out["state"] = contact::stateName(r.state);
                    out["reason"] = contact::reasonName(r.reason);
                    out["suggest"] = plannedAdvice(r);
                }
                return ToolResult::ok(std::move(out), detail);
            }
        }
        if (planned) {
            json out{{"answer", "no"}, {"entity", entity}, {"part", part}, {"at", rounded(at)}};
            out.update(lastAndNext(scan, owner, hand, at));
            const std::string detail = fmt::format("This hand meets nothing at {:.2f} s.", at);
            out["detail"] = detail;
            return ToolResult::ok(std::move(out), detail);
        }
        if (part.find("hand") != std::string::npos) {
            json out{{"answer", "not attempted"}, {"entity", entity}, {"part", part}, {"at", at}};
            const std::string detail = "Nothing asked this hand to touch anything.";
            out["detail"] = detail;
            return ToolResult::ok(std::move(out), detail);
        }
        if (part != "body" && part != "base") {
            return refused(ToolErrorCode::NotFound, fmt::format("{} has no part named '{}'", entity, part),
                           body->parts.empty() ? "no joint of it is named as a foot; its body is 'body'"
                                               : fmt::format("its parts are {} and body", listed(body->parts)),
                           "part");
        }
    }
    json out = head(scan, range);
    out.erase("range");
    out["entity"] = entity;
    out["at"] = rounded(at);
    const NameId who = scan.log.findName(entity);
    json now = json::array();
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (r.begin <= at && r.end >= at && (r.entity == who || r.other == who) && (part.empty() || scan.log.name(r.part) == part)) {
            now.push_back(contactJson(scan, i));
        }
    }
    const bool touching = std::any_of(now.begin(), now.end(), [](const json& c) { return !c.contains("state"); });
    out["answer"] = touching ? "yes" : "no";
    const std::string detail = touching ? fmt::format("{} was touching {} thing(s) at {:.2f} s.", entity, now.size(), at)
                                        : fmt::format("{} was touching nothing at {:.2f} s.", entity, at);
    out["touching"] = std::move(now);
    if (!body->parts.empty() && part.empty()) {
        out["parts"] = body->parts;
    }
    out["detail"] = detail;
    return ToolResult::ok(std::move(out), detail);
}

// ---- contact.responses -----------------------------------------------------------------------

ToolResult responses(const json& args, ai::ToolContext& ctx) {
    Range range;
    if (auto bad = readRange(args, ctx.engine(), range)) {
        return std::move(*bad);
    }
    Asked asked = ask(range, "contact.responses", ctx);
    if (asked.instead) {
        return std::move(*asked.instead);
    }
    const ContactScan& scan = *asked.scan;
    const std::string surface = args.value("surface", std::string{});
    const auto limit = static_cast<std::size_t>(args.value("limit", std::int64_t{40}));
    std::size_t touched = 0;
    std::size_t fired = 0;
    std::size_t held = 0;
    json answers = json::array();
    Leans leans(scan);
    std::optional<std::size_t> nearest;
    json ruleRows = json::array();
    std::map<std::string, std::size_t> surfaces;
    for (std::size_t i = 0; i < scan.log.records().size(); ++i) {
        const Record& r = scan.log.records()[i];
        if (!within(r, range)) {
            continue;
        }
        const std::string& made = scan.log.name(r.surface);
        if (r.state == State::Touched && r.surface != contact::kNoName) {
            ++surfaces[made];
        }
        if (!surface.empty() && made != surface) {
            continue;
        }
        touched += r.state == State::Touched ? 1u : 0u;
        if (r.state == State::Touched && r.with == With::Plant) {
            const Lean lean = leans.of(r);
            const bool did = lean.most >= kLeantAtAll;
            ++(did ? fired : held);
            if (answers.size() < limit) {
                json one{{"contact", scan.log.idOf(r)}, {"do", "bend"}, {"other", scan.log.name(r.other)}, {"at", rounded(r.begin)}, {"fired", did}};
                if (r.instance >= 0) {
                    one["instance"] = r.instance;
                }
                if (did) {
                    one["bend"] = rounded(lean.most, 100.0);
                    one["uprightAt"] = rounded(lean.upright);
                } else if (lean.givesWay <= 0.0f) {
                    one["reason"] = "stands_firm";
                    one["detail"] = "Its motion says givesWay 0.";
                } else if (contact::plantGive(lean.height) * lean.givesWay < 2.0f * kLeantAtAll) {
                    one["reason"] = "too_tall";
                    one["detail"] = fmt::format("A plant {:.1f} m tall hardly gives way to a body. A motion block with a higher givesWay makes it.", lean.height);
                } else {
                    one["reason"] = "too_light";
                    one["detail"] = "The body only grazed its edge.";
                }
                answers.push_back(std::move(one));
            }
        }
        if (r.state != State::Touched && r.reason != contact::Reason::NoGround &&
            (!nearest || r.gap < scan.log.records()[*nearest].gap)) {
            nearest = i;
        }
    }
    std::string detail = fmt::format("{} plant(s) bent aside{}.", fired, held > 0 ? fmt::format(", and {} brushed did not", held) : "");
    // What the scene's rules did.
    const std::vector<contact::Rule>& rules = scan.responder.rules().rules;
    struct Counted {
        std::size_t fired = 0, held = 0;
    };
    std::map<std::pair<std::string, std::string>, Counted> crowd; // by rule and response
    std::vector<Counted> counted(rules.size());
    std::map<std::string, std::size_t> crowdHeld;
    json signals = json::object();
    std::size_t signalled = 0, sounded = 0;
    const std::vector<contact::Answer> ruled = scan.answers(range.from, range.to);
    for (const contact::Answer& a : ruled) {
        if (!surface.empty() && a.cause.surface != surface) {
            continue;
        }
        const char* const what = contact::responseDesc(a.what.kind).name;
        const std::string pulsed = a.what.kind == contact::Do::Pulse ? contact::pulsePath(a.what.text, a.cause) : std::string{};
        const bool nothing = !pulsed.empty() && ctx.engine().params().find(pulsed) == nullptr;
        // One whose place was taken had been going until then.
        const bool silenced = a.what.kind == contact::Do::Sound && !scan.responder.rules().sound.on;
        const bool did = !nothing && !silenced && (a.held == contact::Held::No || (a.held == contact::Held::Budget && a.until > a.cause.at));
        const std::string why = nothing ? "no_parameter"
                                : a.held != contact::Held::No ? contact::heldName(a.held)
                                : silenced ? "sound_off"
                                           : "";
        ++(did ? counted[a.rule].fired : counted[a.rule].held);
        ++(did ? fired : held);
        if (did && a.what.kind == contact::Do::Signal) {
            json& times = signals[a.what.text];
            if (times.is_null()) {
                times = json::array();
            }
            ++signalled;
            if (times.size() < limit) {
                times.push_back(rounded(a.cause.at));
            }
        }
        sounded += did && a.what.kind == contact::Do::Sound ? 1 : 0;
        if (a.cause.crowd && a.cause.index < scan.crowd.people && scan.log.findName(std::string(a.cause.entity)) == contact::kNoName) {
            Counted& c = crowd[{rules[a.rule].name, what}];
            ++(did ? c.fired : c.held);
            if (!did) {
                ++crowdHeld[why];
            }
            continue;
        }
        if (answers.size() >= limit || a.cause.path) { // a trail is a hundred pieces: they are counted
            continue;
        }
        json one{{"rule", rules[a.rule].name}, {"do", what}, {"entity", a.cause.entity}, {"other", a.cause.other},
                 {"surface", a.cause.surface}, {"at", rounded(a.cause.at)}, {"fired", did}};
        if (a.cause.index < scan.log.records().size()) {
            one["contact"] = scan.log.idOf(scan.log.records()[a.cause.index]);
        }
        if (did && a.what.seconds() > 0.0) {
            one["until"] = a.until < contact::kOpen ? json(rounded(a.until)) : json("the end");
        }
        if (!a.what.text.empty()) {
            one[a.what.kind == contact::Do::Signal ? "signal" : "parameter"] = pulsed.empty() ? a.what.text : pulsed;
        }
        if (!why.empty()) {
            one["reason"] = why;
            one["detail"] = nothing ? fmt::format("There is no parameter '{}'. parameter.list has the paths.", pulsed)
                            : a.held == contact::Held::Budget && a.what.kind == contact::Do::Sound
                                ? std::string("As many sounds as may were already playing. contact.set_tier allows more of them.")
                            : a.held == contact::Held::Budget
                                ? fmt::format("Newer {}s took its place{}. contact.set_tier allows more of them.", what, did ? " before it was done" : "")
                            : a.held == contact::Held::TooLight
                                ? fmt::format("It was touched too lightly: {:.2f}, and the rule's minIntensity is {:.2f}.", a.cause.intensity,
                                              rules[a.rule].when.minIntensity)
                            : a.held == contact::Held::Again ? std::string("It was still making the sound before: a second one at once would only be a blur.")
                            : a.held == contact::Held::Already ? std::string("It was touching already when the piece began.")
                            : a.held == contact::Held::No ? std::string("Contact sounds are off here: contact.set_sound turns them on.")
                                : "The rule is off here: disabled, or an override turns it off.";
        }
        answers.push_back(std::move(one));
    }
    if (rules.empty()) {
        detail += " The scene has no contact rules, so nothing else answers: contact.set_rule adds one.";
    } else {
        json list = json::array();
        std::vector<std::string> silent;
        for (std::size_t i = 0; i < rules.size(); ++i) {
            list.push_back({{"rule", rules[i].name}, {"fired", counted[i].fired}, {"suppressed", counted[i].held}});
            if (counted[i].fired + counted[i].held == 0) {
                silent.push_back(rules[i].name);
            }
        }
        ruleRows = std::move(list);
        detail += fmt::format(" The scene's rules made {} response(s) in this range.",
                              std::count_if(ruled.begin(), ruled.end(), [](const contact::Answer& a) { return a.held == contact::Held::No; }));
        if (!silent.empty() && touched > 0) {
            detail += fmt::format(" Nothing touched here is what these look for: {}. 'surfaces' has what was touched.", listed(silent));
        }
    }
    json out = head(scan, range);
    out["fired"] = fired;
    out["suppressed"] = held;
    out["responses"] = std::move(answers);
    out["contacts"] = touched;
    out["rules"] = std::move(ruleRows);
    out["surfaces"] = surfaces;
    if (signalled > 0) {
        out["signals"] = std::move(signals);
    }
    if (!crowd.empty()) {
        json rows = json::array();
        for (const auto& [key, c] : crowd) {
            rows.push_back({{"rule", key.first}, {"do", key.second}, {"fired", c.fired}, {"suppressed", c.held}});
        }
        out["crowd"] = {{"responses", std::move(rows)}, {"suppressedBecause", crowdHeld}, {"detail", "A crowd's responses are counted, not listed."}};
    }
    const contact::SoundSwitch& heard = scan.responder.rules().sound;
    out["sound"] = !contact::playsSounds(scan.responder.rules())
                       ? std::string("No rule plays a sound: contact.set_rule gives one {\"sound\": {\"play\": \"step\"}}.")
                   : !heard.on ? std::string("Contact sounds are off: contact.set_sound turns them on.")
                               : fmt::format("{} sound(s) play here, under the music{}.", sounded,
                                             heard.level < 0.0f ? fmt::format(" and {:g} dB down", -heard.level) : "");
    if (touched == 0 && ruled.empty()) {
        detail = surface.empty() ? "Nothing was touched in this range, so there was nothing to answer."
                                 : fmt::format("Nothing made of {} was touched in this range, so there was nothing to answer.", surface);
        if (nearest) {
            out["nearest"] = contactJson(scan, *nearest);
        }
    }
    out["detail"] = detail;
    return ToolResult::ok(std::move(out), detail);
}

ToolResult summary(const json& args, ai::ToolContext& ctx) {
    Range range;
    if (auto bad = readRange(args, ctx.engine(), range)) {
        return std::move(*bad);
    }
    Asked asked = ask(range, "contact.summary", ctx);
    if (asked.instead) {
        return std::move(*asked.instead);
    }
    const ContactScan& scan = *asked.scan;
    json out = head(scan, range);
    json rows = entityRows(scan, range);
    const std::size_t total = rows.size();
    const auto limit = static_cast<std::size_t>(args.value("limit", std::int64_t{50}));
    std::stable_sort(rows.begin(), rows.end(), [](const json& a, const json& b) { return a["footfalls"].get<std::uint64_t>() > b["footfalls"].get<std::uint64_t>(); });
    if (rows.size() > limit) {
        rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(limit), rows.end());
    }
    out["entities"] = std::move(rows);
    out["entityCount"] = total;
    out["plantsInScene"] = scan.plants.size();
    if (scan.crowd.people > 0) {
        out["crowd"] = crowdJson(scan, range);
    }
    return ToolResult::ok(std::move(out), fmt::format("{} thing(s) that move{}", total,
                                                     scan.crowd.people > 0 ? fmt::format(" and a crowd of {}", scan.crowd.people) : ""));
}

// ---- editing the rules (ADR-3238) ---------------------------------------------------------------

json responseSchema() {
    json kinds = json::object();
    for (const contact::ResponseDesc& d : contact::responseKinds()) {
        json fields = json::object();
        for (const contact::FieldDesc& f : d.fields) {
            switch (f.kind) {
                case contact::FieldKind::Number: fields[f.name] = schema::number(f.docs, f.least, f.most); break;
                case contact::FieldKind::Color: fields[f.name] = schema::array(schema::number("", 0.0, 1.0), f.docs, 3, 3); break;
                case contact::FieldKind::Choice: fields[f.name] = schema::string(f.docs, {f.choices.begin(), f.choices.end()}); break;
                case contact::FieldKind::Text: fields[f.name] = schema::string(f.docs); break;
            }
        }
        kinds[d.name] = schema::object(fields);
        kinds[d.name]["description"] = d.docs;
    }
    json out = schema::object(kinds);
    out["description"] = "One of these, with only the settings to change from the usual: {\"glow\": {\"color\": [0.2, 1, 0.8]}}";
    return out;
}

json budgetSchema(std::int64_t most) {
    return schema::object({{"featured", schema::integer("At once, for characters", 0, most)}, {"crowd", schema::integer("At once, for crowds", 0, most)}});
}

json contactsBlock(const scene::Composition& comp) {
    json j = contact::rulesToJson(comp.contactRules());
    for (const char* key : {"surfaces", "rules", "overrides"}) {
        if (!j.contains(key)) {
            j[key] = json::array();
        }
    }
    return j;
}

ToolResult noScene() {
    return refused(ToolErrorCode::FailedPrecondition, "this project has no scene, so nothing in it can touch",
                   "create a project with a scene, or open one that has a scene");
}

// Checks the block as a scene file's is, puts it in, and answers with it.
ToolResult commit(ai::ToolContext& ctx, const json& block, const std::string& what) {
    auto rules = contact::rulesFromJson(block);
    if (!rules) {
        std::string message = rules.error().message;
        if (message.starts_with("contacts: ")) {
            message.erase(0, 10);
        }
        return refused(ToolErrorCode::InvalidArguments, message, "nothing was changed: correct that and call this again");
    }
    ctx.engine().composition()->setContactRules(std::move(*rules));
    ctx.engine().rebind(); // a rule can send a signal routes name
    ctx.changes().note("contacts", what);
    return ToolResult::ok(json{{"contacts", contact::rulesToJson(ctx.engine().composition()->contactRules())},
                               {"next", "contact.responses says what the rules do in the piece"}},
                          what);
}

json* rowNamed(json& list, const std::string& name) {
    for (json& one : list) {
        if (one.value("name", std::string{}) == name) {
            return &one;
        }
    }
    return nullptr;
}

ToolResult notThere(const json& list, const char* what, const std::string& name) {
    std::vector<std::string> names;
    for (const json& one : list) {
        names.push_back(one.value("name", std::string{}));
    }
    return refused(ToolErrorCode::NotFound, fmt::format("there is no {} named '{}'", what, name),
                   names.empty() ? fmt::format("the scene has no {}s", what) : fmt::format("there is {}", listed(names)), "name");
}

// A rule or a surface: made, changed where `args` says, or taken away.
ToolResult setNamed(const json& args, ai::ToolContext& ctx, const char* list, const char* what) {
    if (ctx.engine().composition() == nullptr) {
        return noScene();
    }
    json block = contactsBlock(*ctx.engine().composition());
    const std::string name = args.at("name").get<std::string>();
    json* row = rowNamed(block[list], name);
    if (args.value("remove", false)) {
        if (row == nullptr) {
            return notThere(block[list], what, name);
        }
        std::erase_if(block[list].get_ref<json::array_t&>(), [&](const json& one) { return one.value("name", std::string{}) == name; });
        if (std::string_view(list) == "rules") { // and what changes it
            std::erase_if(block["overrides"].get_ref<json::array_t&>(), [&](const json& one) { return one.value("rule", std::string{}) == name; });
        }
        return commit(ctx, block, fmt::format("{} '{}' removed", what, name));
    }
    const bool made = row == nullptr;
    if (made) {
        block[list].push_back(json{{"name", name}});
        row = &block[list].back();
    }
    for (const auto& [key, value] : args.items()) {
        if (key != "remove") {
            (*row)[key] = value;
        }
    }
    return commit(ctx, block, fmt::format("{} '{}' {}", what, name, made ? "added" : "changed"));
}

ToolResult setOverride(const json& args, ai::ToolContext& ctx) {
    if (ctx.engine().composition() == nullptr) {
        return noScene();
    }
    json block = contactsBlock(*ctx.engine().composition());
    const std::string rule = args.at("rule").get<std::string>();
    if (rowNamed(block["rules"], rule) == nullptr) {
        return notThere(block["rules"], "rule", rule);
    }
    if (args.contains("shot") && ctx.engine().sequence().shotNamed(args.at("shot").get<std::string>()) == nullptr) {
        std::vector<std::string> names;
        for (const seq::Shot& s : ctx.engine().sequence().shots) {
            names.push_back(s.name);
        }
        return refused(ToolErrorCode::NotFound, fmt::format("there is no shot named '{}'", args.at("shot").get<std::string>()),
                       names.empty() ? "this project has no shots: pass from and to, in seconds" : fmt::format("the shots are {}", listed(names)), "shot");
    }
    const auto same = [&](const json& one) {
        constexpr std::array kWhich{"rule", "shot", "from", "to", "entity"};
        return std::all_of(kWhich.begin(), kWhich.end(),
                           [&](const char* key) { return one.value(key, json()) == args.value(key, json()); });
    };
    const std::size_t replaced = std::erase_if(block["overrides"].get_ref<json::array_t&>(), same);
    if (args.value("remove", false)) {
        if (replaced == 0) {
            return refused(ToolErrorCode::NotFound, fmt::format("nothing changes '{}' there", rule),
                           "pass the rule, shot or seconds, and entity it was made with");
        }
        return commit(ctx, block, fmt::format("'{}' is as it is elsewhere again", rule));
    }
    json one = args;
    one.erase("remove");
    block["overrides"].push_back(std::move(one));
    return commit(ctx, block, fmt::format("'{}' changed there", rule));
}

ToolResult setTier(const json& args, ai::ToolContext& ctx) {
    if (ctx.engine().composition() == nullptr) {
        return noScene();
    }
    json block = contactsBlock(*ctx.engine().composition());
    if (args.contains("crowd")) {
        block["crowd"] = args.at("crowd");
    }
    for (const auto& [kind, b] : args.value("budgets", json::object()).items()) {
        for (const auto& [key, n] : b.items()) {
            block["budgets"][kind][key] = n;
        }
    }
    return commit(ctx, block, "shares changed");
}

ToolResult setSound(const json& args, ai::ToolContext& ctx) {
    if (ctx.engine().composition() == nullptr) {
        return noScene();
    }
    json block = contactsBlock(*ctx.engine().composition());
    for (const auto& [key, v] : args.items()) {
        block["sound"][key] = v;
    }
    return commit(ctx, block, "contact sounds changed");
}

void addEdit(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = schema::object({{"contacts", anything("The scene's contacts block as it now is")},
                                                   {"next", schema::string("What to do next")}},
                                                  {}, true);
    ai::ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true;
    a.requiresMainThread = true;
    a.requirements = {"composition"};
    a.executionClass = ai::ExecutionClass::Structural;
    tool.definition.annotations = ai::withLive(a, ai::LiveShow::Never, "changes the scene's rules, which its contacts are then worked out again for");
    tool.definition.since = kApiLevel;
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

json answerSchema(json properties) {
    properties["state"] = schema::string("'scanning': the piece is being read; job.wait the job, then ask again. In an explanation, how it stood");
    properties["job"] = schema::string("The job reading the piece, while scanning");
    properties["range"] = anything("[start, end] in seconds");
    properties["exact"] = schema::boolean("The same contacts a render of the piece has");
    properties["live"] = schema::string("How a live show can differ, when characters find their own way");
    properties["detail"] = schema::string("The answer in a sentence");
    return schema::object(properties, {}, true);
}

} // namespace

void registerContactTools(ai::ToolRegistry& registry) {
    const json entity = schema::string("A character, an entity, or a model a timeline track moves");
    json queryArgs = rangeSchema();
    queryArgs["entity"] = entity;
    queryArgs["part"] = schema::string("left_foot, right_foot, body, base: as contact.summary lists them");
    queryArgs["with"] = schema::string("Only contacts with this", {"ground", "water", "plant", "character", "object"});
    queryArgs["kind"] = schema::string("Only contacts of this kind", {"foot", "hand", "body", "object", "landing"});
    queryArgs["other"] = schema::string("Only contacts with this node or entity");
    queryArgs["surface"] = schema::string("Only contacts with this surface: moss, sand, water, ...");
    queryArgs["state"] = schema::string("touched (the default), missed (should have touched and did not), or any", {"touched", "missed", "any"});
    queryArgs["limit"] = schema::integer("Most contacts listed (default 40)", 0, 500);
    queryArgs["offset"] = schema::integer("Start here: nextOffset of the page before", 0);
    add(registry, "contact.query", "What touched what",
        "The contacts in a shot or a range of seconds: each footfall, brush against a plant, bump and landing, with when, "
        "where, on what surface and how hard. The answer is worked out for the whole piece without rendering, and is the "
        "same whatever has been played. It is what a render has; a live show can differ, and 'live' says so. The first question about a changed project starts a job and returns {state: "
        "'scanning', job}: job.wait it, then ask again. Needs nothing set up in the scene. An empty answer says why.",
        schema::object(queryArgs),
        answerSchema({{"total", schema::integer("Contacts that match")},
                      {"summary", anything("How many of each kind")},
                      {"nearMisses", schema::integer("Steps that should have touched and did not")},
                      {"contacts", anything("[{id, kind, with, other, surface, begin, end, point, intensity}], in order")},
                      {"nextOffset", schema::integer("Pass as offset for the next page")},
                      {"plants", anything("With with: 'plant': [{node, plants, instances, bend, uprightAt}]: bend is the most any of them leant, 0 upright and 1 flat; uprightAt is the second the last of them stands straight again")},
                      {"crowd", anything("What the crowd touched, counted")},
                      {"why", schema::string("Why nothing matched")}}),
        query);

    json explainArgs = rangeSchema();
    explainArgs["entity"] = entity;
    explainArgs["part"] = schema::string("left_foot, right_hand, body: which part of it");
    explainArgs["at"] = schema::number("The second to look at", 0.0);
    explainArgs["target"] = schema::string("A node or entity: did it touch this, and if not, how near did it come");
    add(registry, "contact.explain", "Why something touched, or did not",
        "One question about one thing. With part and at: was this foot on the ground then, how far off was it drawn, and "
        "why. With target: did it touch that, and if not, how near it came and when. With at alone: everything it was "
        "touching. Starts a job on the first question about a changed project, as contact.query does.",
        schema::object(explainArgs, {"entity"}),
        answerSchema({{"answer", schema::string("yes, no, touched, not touched or not attempted")},
                      {"reason", schema::string("Why not")},
                      {"gap", schema::number("Metres from the ground at its nearest")},
                      {"tolerance", schema::number("Metres within which a foot counts as on the ground")},
                      {"lastContact", anything("The part's contact before")},
                      {"nextContact", anything("And after")},
                      {"nearest", anything("{at, gap, point}: the closest it came to the target")},
                      {"carry", anything("For a touch that takes the thing along: {carried, from, to, why, notes, letGo: {lies: rests, in the air or in the "
                                         "ground, gap in metres (under zero: into it), on}, release, when it was to fall or be thrown: {flies, why, passes: the second it is where "
                                         "it was thrown to, when that is in the air, lands: {at, place, on}, missed: metres from there, taken: by a hand, rests: {at, place}}}")},
                      {"suggest", schema::string("What would change it")}}),
        explain);

    json responseArgs = rangeSchema();
    responseArgs["surface"] = schema::string("Only contacts with this surface");
    responseArgs["limit"] = schema::integer("Most responses listed (default 40)", 0, 500);
    add(registry, "contact.responses", "What answered the contacts",
        "What the scene did because of its contacts in a shot or a range: what fired, what was held back and why. "
        "Plants bend aside by themselves, imported ones too, and spring back; each says how far. What the scene's own rules "
        "did follows, by rule: glows, bursts, ripples, marks, signals, pulses and sounds. An answer of none says how many contacts there "
        "were and what they were with.",
        schema::object(responseArgs),
        answerSchema({{"fired", schema::integer("Responses that happened")},
                      {"suppressed", schema::integer("Responses held back")},
                      {"responses", anything("[{contact, do, rule, entity, other, surface, instance, at, until, fired, bend, uprightAt, signal, parameter, reason, detail}]: plants first, then the rules' in order")},
                      {"rules", anything("[{rule, fired, suppressed}]: every rule of the scene")},
                      {"signals", anything("{name: [seconds]}: what the rules sent")},
                      {"crowd", anything("What a crowd's feet set off, counted")},
                      {"sound", schema::string("What contacts do for sound")},
                      {"contacts", schema::integer("Contacts that could have been answered")},
                      {"nearest", anything("The nearest miss, when nothing touched")},
                      {"surfaces", anything("What was touched in the range, by surface")}}),
        responses);

    // ---- the rules (ADR-3238) ----
    const json names = json{{"anyOf", json::array({schema::string("One name"), schema::array(schema::string("A name"), "Any of these")})}};
    const auto namesWith = [&](const char* docs) {
        json n = names;
        n["description"] = docs;
        return n;
    };
    const json remove = schema::boolean("Take it away instead");
    addEdit(registry, "contact.set_rule", "Say what answers a contact",
            "Add a rule, or change the parts given of one that exists: when something touches something, do these. Glows and "
            "bursts show where it was touched, ripples spread on water, a mark is a print that stays, a signal drives effects and routes as a beat does (and, through audio.set_feeds, all that follows the music's hits), and "
            "a pulse moves a parameter for a moment. A path-traced picture shows no glows, bursts, ripples or marks. Leave parts of 'when' out to match anything. Then contact.responses says "
            "what it does in the piece.",
            schema::object({{"name", schema::string("The rule's name")},
                            {"when", schema::object({{"kind", namesWith("foot, hand, body, object, landing")},
                                                     {"with", namesWith("ground, water, plant, character, object")},
                                                     {"surface", namesWith("moss, sand, water, ...: as contact.summary lists them, or contact.set_surface names them")},
                                                     {"entity", namesWith("Who touches: a character, an entity or a crowd's group. 'visitor*' is every name that begins so")},
                                                     {"other", namesWith("What is touched, by node")},
                                                     {"minIntensity", schema::number("Only as hard as this: a step is about 0.2 to 0.5, a landing up to 1", 0.0, 1.0)}})},
                            {"do", schema::array(responseSchema(), "What to do, one response each")},
                            {"enabled", schema::boolean("false keeps the rule and stops it")},
                            {"remove", remove}},
                           {"name"}),
            [](const json& args, ai::ToolContext& ctx) { return setNamed(args, ctx, "rules", "rule"); });
    addEdit(registry, "contact.set_surface", "Name a surface",
            "Name what is touched, for rules and answers: everything whose material or node has one of these words in its name, "
            "or whose node has the tag. Surfaces are named from materials by themselves; use this where that name is wrong or "
            "too general.",
            schema::object({{"name", schema::string("The surface, as rules use it: moss, sand, metal")},
                            {"match", schema::object({{"material", namesWith("A word of the material's name")},
                                                      {"node", namesWith("A word of the node's name")},
                                                      {"tag", namesWith("A tag of the node")}})},
                            {"remove", remove}},
                           {"name"}),
            [](const json& args, ai::ToolContext& ctx) { return setNamed(args, ctx, "surfaces", "surface"); });
    addEdit(registry, "contact.set_override", "Change a rule for one shot",
            "Change a rule for one shot, or for seconds from and to, and for one character if named: turn it on or off, or set "
            "any of its settings, as {\"glow.radius\": 2, \"burst.count\": 80}. The same rule, shot and entity again replaces it.",
            schema::object({{"rule", schema::string("The rule it changes")},
                            {"shot", schema::string("A shot of the sequence")},
                            {"from", schema::number("Seconds, without a shot", 0.0)},
                            {"to", schema::number("Seconds, without a shot", 0.0)},
                            {"entity", schema::string("Only for this one")},
                            {"enabled", schema::boolean("On or off there")},
                            {"set", json{{"type", "object"}, {"description", "{\"response.setting\": value}"}}},
                            {"remove", remove}},
                           {"rule"}),
            setOverride);
    addEdit(registry, "contact.set_tier", "Share out the detail",
            "How many responses may show at once: 'featured' for characters, 'crowd' for crowds, each its own share, so a crowd "
            "never takes a lead's. When there are more, the newest show; a sound that finds no place is not played. 'crowd' at the top names characters that count as a "
            "crowd. Contacts themselves are the same whatever is set here.",
            schema::object({{"crowd", namesWith("Characters that count as a crowd; 'extra*' is every name that begins so. [] is none")},
                            {"budgets", schema::object({{"glow", budgetSchema(4096)}, {"burst", budgetSchema(256)}, {"ripple", budgetSchema(32)}, {"sound", budgetSchema(16)}, {"mark", budgetSchema(16384)}})}}),
            setTier);
    addEdit(registry, "contact.set_sound", "Contact sounds on, off or lower",
            "Turn every contact sound of the scene on or off, or all of them down together. Each already lies 12 dB under the "
            "music as it starts, so they never cover it. contact.set_rule says which contacts sound. A live show does not play them.",
            schema::object({{"on", schema::boolean("Whether they are heard")},
                            {"level", schema::number("dB down from their place, 0 as they are", contact::kSoundLevelLeast, 0.0)}}),
            setSound);

    json summaryArgs = rangeSchema();
    summaryArgs["limit"] = schema::integer("Most entities listed (default 50)", 0, 500);
    add(registry, "contact.summary", "Contacts at a glance",
        "Everything that moves in a shot or a range with how often it touched things: footfalls, landings, plants "
        "brushed, bumps, near misses, the surfaces under it and the names of its parts. Start here.",
        schema::object(summaryArgs),
        answerSchema({{"entities", anything("[{entity, character, parts, footfalls, landings, plants, bumps, nearMisses, surfaces}]")},
                      {"entityCount", schema::integer("How many there are")},
                      {"plantsInScene", schema::integer("Plants that can be brushed")},
                      {"crowd", anything("What the crowd touched, counted")}}),
        summary);
}

} // namespace avgen::api
