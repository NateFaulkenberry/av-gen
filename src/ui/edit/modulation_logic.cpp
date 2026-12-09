#include "ui/edit/modulation_logic.hpp"

#include "params/processor.hpp"
#include "params/serialization.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>

namespace avgen::ui::edit {

using nlohmann::json;

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool contains(const std::string& haystackLower, const std::string& needleLower) {
    return haystackLower.find(needleLower) != std::string::npos;
}

std::string str(const json& j, const char* key, std::string fallback = {}) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : fallback;
}
double num(const json& j, const char* key, double fallback) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}
bool flag(const json& j, const char* key, bool fallback) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

std::string valueText(const json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "on" : "off";
    }
    if (v.is_number_integer()) {
        return std::to_string(v.get<long long>());
    }
    if (v.is_number()) {
        std::string s = fmt::format("{:.3f}", v.get<double>());
        while (!s.empty() && s.back() == '0') {
            s.pop_back();
        }
        if (!s.empty() && s.back() == '.') {
            s.pop_back();
        }
        return s;
    }
    return v.dump();
}

// The chain's stages in the order the engine runs them, each with the keys it owns.
struct StageDef {
    const char* name;
    std::vector<const char*> keys;
};
const std::vector<StageDef>& stageDefs() {
    static const std::vector<StageDef> defs = {
        {"Delay", {"delayMs"}},
        {"Gain", {"gain"}},
        {"Offset", {"offset"}},
        {"Curve", {"curve", "curveAmount"}},
        {"Clamp", {"clampEnabled", "clampMin", "clampMax"}},
        {"Threshold", {"threshold", "thresholdLevel"}},
        {"Smoothing", {"attackMs", "decayMs", "springHz", "springDamping"}},
        {"Envelope",
         {"envelope", "envelopeHoldMs", "envelopeFallPerSecond", "envelopeRefractoryMs", "envelopeRearm"}},
        {"Remap", {"remapEnabled", "remapInMin", "remapInMax", "remapOutMin", "remapOutMax"}},
        {"Normalise", {"normalizeFloor", "normalizeSeconds", "normalizeSmoothMs"}},
        {"Trend", {"trendFastMs", "trendFloor", "trendSeconds"}},
        {"Integrate", {"integrate", "integrateMin", "integrateMax"}},
    };
    return defs;
}

std::vector<std::string> toStrings(const std::vector<std::string_view>& v) {
    return std::vector<std::string>(v.begin(), v.end());
}

} // namespace

double clampDepth(double amount) {
    if (!std::isfinite(amount)) {
        return 0.0;
    }
    return std::clamp(amount, kDepthMin, kDepthMax);
}

std::string depthText(double amount) { return fmt::format("{:+.2f}", amount); }

// ---- the rows ------------------------------------------------------------------------------------------------------

std::string RouteRow::identity() const {
    return fmt::format("{}|{}|{}|{}|{}", source, target, component, op, owner);
}

std::string RouteRow::title() const { return source + " -> " + target; }

RouteList parseRouteList(const json& result) {
    RouteList out;
    if (!result.is_object()) {
        return out;
    }
    out.masterGain = num(result, "masterGain", 1.0);
    if (const auto it = result.find("routes"); it != result.end() && it->is_array()) {
        for (const json& j : *it) {
            if (!j.is_object() || !j.contains("source") || !j.contains("target") || !j.at("source").is_string() ||
                !j.at("target").is_string()) {
                continue;
            }
            RouteRow r;
            r.index = static_cast<int>(num(j, "index", static_cast<double>(out.rows.size())));
            r.source = j.at("source").get<std::string>();
            r.target = j.at("target").get<std::string>();
            r.component = static_cast<int>(num(j, "component", -1.0));
            r.amount = num(j, "amount", 0.0);
            r.op = str(j, "op", "add");
            r.polarity = str(j, "polarity", "unipolar");
            r.enabled = flag(j, "enabled", true);
            r.bound = flag(j, "bound", true);
            r.lastOutput = num(j, "lastOutput", 0.0);
            r.owner = str(j, "owner");
            if (const auto c = j.find("chain"); c != j.end() && c->is_object()) {
                r.chain = *c;
            }
            if (const auto l = j.find("liveness"); l != j.end() && l->is_object()) {
                r.verdict = str(*l, "verdict");
                if (const auto f = l->find("findings"); f != l->end() && f->is_array()) {
                    for (const json& finding : *f) {
                        if (finding.is_object()) {
                            r.findings.push_back({str(finding, "rule"), str(finding, "verdict"), str(finding, "reason")});
                        }
                    }
                }
            }
            out.rows.push_back(std::move(r));
        }
    }
    out.total = static_cast<std::size_t>(num(result, "total", static_cast<double>(out.rows.size())));
    return out;
}

std::vector<std::size_t> visibleRoutes(const std::vector<RouteRow>& rows, const std::string& targetPath,
                                       const std::string& fragment) {
    const std::string needle = lower(fragment);
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const RouteRow& r = rows[i];
        if (!targetPath.empty() && r.target != targetPath) {
            continue;
        }
        if (!needle.empty() && !contains(lower(r.source), needle) && !contains(lower(r.target), needle) &&
            !contains(lower(r.owner), needle)) {
            continue;
        }
        out.push_back(i);
    }
    return out;
}

std::string verdictText(const RouteRow& row) {
    if (row.verdict.empty() || row.verdict == "live") {
        return {};
    }
    std::string reason;
    for (const RouteFinding& f : row.findings) {
        if (f.verdict == row.verdict) {
            reason = f.reason;
            break;
        }
    }
    if (reason.empty() && !row.findings.empty()) {
        reason = row.findings.front().reason;
    }
    return reason.empty() ? row.verdict : row.verdict + ": " + reason;
}

// ---- chain ---------------------------------------------------------------------------------------------------------

std::vector<ChainStage> chainStages(const json& chain) {
    std::vector<ChainStage> out;
    if (!chain.is_object()) {
        return out;
    }
    static const json fresh = params::chainToJson(params::ProcessorChain{});
    for (const StageDef& def : stageDefs()) {
        std::string values;
        for (const char* key : def.keys) {
            const auto it = chain.find(key);
            if (it == chain.end()) {
                continue;
            }
            const auto base = fresh.find(key);
            if (base != fresh.end() && *base == *it) {
                continue; // the same as a fresh chain says nothing
            }
            if (base != fresh.end() && base->is_number() && it->is_number() &&
                std::abs(base->get<double>() - it->get<double>()) < 1e-9) {
                continue;
            }
            values += (values.empty() ? "" : ", ") + std::string(key) + " " + valueText(*it);
        }
        if (!values.empty()) {
            out.push_back({def.name, std::move(values)});
        }
    }
    return out;
}

json chainDefault(const std::string& key) {
    static const json fresh = params::chainToJson(params::ProcessorChain{});
    const auto it = fresh.find(key);
    return it == fresh.end() ? json() : *it;
}

// ---- a route being made --------------------------------------------------------------------------------------------

RouteDraft draftFromRow(const RouteRow& row) {
    RouteDraft d;
    d.source = row.source;
    d.target = row.target;
    d.amount = row.amount;
    d.op = row.op;
    d.polarity = row.polarity;
    d.component = row.component;
    // Only what differs from a fresh chain: the copy stays small and the form shows what the route does.
    static const json fresh = params::chainToJson(params::ProcessorChain{});
    if (row.chain.is_object()) {
        for (const auto& [k, v] : row.chain.items()) {
            const auto base = fresh.find(k);
            if (base == fresh.end() || *base != v) {
                d.chain[k] = v;
            }
        }
    }
    return d;
}

DraftCheck checkDraft(const RouteDraft& d) {
    if (d.source.empty()) {
        return {false, "Pick a source: the signal that will move the target."};
    }
    if (d.target.empty()) {
        return {false, "Pick a target: the parameter the signal will move."};
    }
    if (!std::isfinite(d.amount) || d.amount < kDepthMin || d.amount > kDepthMax) {
        return {false, fmt::format("Depth must be between {:.0f} and {:.0f}.", kDepthMin, kDepthMax)};
    }
    const auto known = [](const std::vector<std::string>& names, const std::string& v) {
        return std::find(names.begin(), names.end(), v) != names.end();
    };
    if (!known(opNames(), d.op)) {
        return {false, "Unknown operation: " + d.op};
    }
    if (!known(polarityNames(), d.polarity)) {
        return {false, "Unknown polarity: " + d.polarity};
    }
    if (d.component < -1 || d.component > 3) {
        return {false, "The component is 0 to 3, or all."};
    }
    if (!d.chain.is_object()) {
        return {false, "The chain must be a set of stage values."};
    }
    const auto keys = params::chainFileKeys();
    for (const auto& [k, v] : d.chain.items()) {
        if (std::find(keys.begin(), keys.end(), std::string_view(k)) == keys.end()) {
            return {false, "Unknown chain setting: " + k};
        }
    }
    if (!d.chain.empty()) {
        const auto parsed = params::chainFromJson(d.chain); // the engine's own reader, so its limits are the engine's
        if (!parsed) {
            return {false, parsed.error().message};
        }
    }
    return {true, {}};
}

json createArgs(const RouteDraft& d) {
    json a = json{{"source", d.source}, {"target", d.target}, {"amount", d.amount}};
    if (d.op != "add") {
        a["op"] = d.op;
    }
    if (d.polarity != "unipolar") {
        a["polarity"] = d.polarity;
    }
    if (d.component >= 0) {
        a["component"] = d.component;
    }
    if (d.chain.is_object() && !d.chain.empty()) {
        a["chain"] = d.chain;
    }
    return a;
}

RouteEdit setRouteArgs(const RouteRow& before, const RouteDraft& d) {
    const RouteDraft was = draftFromRow(before);
    RouteEdit e;
    e.args = json{{"index", before.index}};
    if (d.source != was.source) {
        e.args["source"] = d.source;
        e.changed = true;
    }
    if (d.op != was.op) {
        e.args["op"] = d.op;
        e.changed = true;
    }
    if (d.polarity != was.polarity) {
        e.args["polarity"] = d.polarity;
        e.changed = true;
    }
    if (d.component != was.component) {
        e.args["component"] = d.component;
        e.changed = true;
    }
    if (d.chain != was.chain) {
        e.args["chain"] = d.chain.is_object() ? d.chain : json::object();
        e.changed = true;
    }
    return e;
}

std::string editLabel(const RouteRow& before) { return "Edit route " + before.title(); }

std::string createLabel(const RouteDraft& d) { return "Route " + d.source + " -> " + d.target; }

const std::vector<std::string>& opNames() {
    static const std::vector<std::string> v = toStrings(params::modOpNames());
    return v;
}
const std::vector<std::string>& polarityNames() {
    static const std::vector<std::string> v = toStrings(params::polarityNames());
    return v;
}
const std::vector<std::string>& curveNames() {
    static const std::vector<std::string> v = toStrings(params::curveTypeNames());
    return v;
}
const std::vector<std::string>& thresholdNames() {
    static const std::vector<std::string> v = toStrings(params::thresholdModeNames());
    return v;
}
const std::vector<std::string>& envelopeNames() {
    static const std::vector<std::string> v = toStrings(params::envelopeModeNames());
    return v;
}

// ---- the source picker ---------------------------------------------------------------------------------------------

std::vector<SignalGroup> groupSignals(const json& result) {
    std::vector<SignalGroup> groups;
    if (!result.is_object()) {
        return groups;
    }
    const auto it = result.find("signals");
    if (it == result.end() || !it->is_array()) {
        return groups;
    }
    for (const json& s : *it) {
        if (!s.is_object() || !s.contains("name") || !s.at("name").is_string()) {
            continue;
        }
        SignalRow row;
        row.name = s.at("name").get<std::string>();
        row.label = str(s, "label");
        row.isEvent = flag(s, "isEvent", false);
        row.min = num(s, "min", 0.0);
        row.max = num(s, "max", 1.0);
        const std::size_t dot = row.name.find('.');
        const std::string group = dot == std::string::npos ? row.name : row.name.substr(0, dot);
        auto g = std::find_if(groups.begin(), groups.end(), [&](const SignalGroup& x) { return x.name == group; });
        if (g == groups.end()) {
            groups.push_back({group, {}});
            g = groups.end() - 1;
        }
        g->rows.push_back(std::move(row));
    }
    return groups;
}

std::size_t signalCount(const std::vector<SignalGroup>& groups) {
    std::size_t n = 0;
    for (const SignalGroup& g : groups) {
        n += g.rows.size();
    }
    return n;
}

// ---- the remove confirm --------------------------------------------------------------------------------------------

std::optional<int> RemoveConfirm::confirm(const RouteRow& row) {
    const bool ok = armedFor(row);
    armed_.reset();
    if (!ok) {
        return std::nullopt;
    }
    return row.index;
}

void RemoveConfirm::reconcile(const std::vector<RouteRow>& rows) {
    if (!armed_) {
        return;
    }
    const auto it = std::find_if(rows.begin(), rows.end(), [&](const RouteRow& r) { return r.index == armed_->index; });
    if (it == rows.end() || it->identity() != armed_->identity) {
        armed_.reset();
    }
}

} // namespace avgen::ui::edit
