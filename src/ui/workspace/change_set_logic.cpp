#include "ui/workspace/change_set_logic.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <set>

namespace avgen::ui::workspace {

namespace {

const nlohmann::json& member(const nlohmann::json& j, const char* key) {
    static const nlohmann::json kNull;
    if (!j.is_object()) {
        return kNull;
    }
    const auto it = j.find(key);
    return it == j.end() ? kNull : *it;
}

std::vector<nlohmann::json> list(const nlohmann::json& j, const char* key) {
    const nlohmann::json& m = member(j, key);
    return m.is_array() ? m.get<std::vector<nlohmann::json>>() : std::vector<nlohmann::json>{};
}

std::string text(const nlohmann::json& v) {
    if (v.is_string()) {
        return v.get<std::string>();
    }
    if (v.is_object()) {
        for (const char* key : {"path", "id", "name"}) {
            if (const auto it = v.find(key); it != v.end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
    }
    return v.dump();
}

std::string plural(std::size_t n, const char* one, const char* many) {
    return fmt::format("{} {}", n, n == 1 ? one : many);
}

// True for a path that lives under a node ("nodes/Glow/opacity"), whose owner is then the node's name.
bool isNodePath(const std::string& path) { return path.rfind("nodes/", 0) == 0; }

// "nodes/Glow/emissiveBoost" -> "Glow"; "scene/volumeDensity" -> "scene".
std::string owner(const std::string& path) {
    const std::size_t slash = path.find('/');
    if (slash == std::string::npos) {
        return path;
    }
    const std::string head = path.substr(0, slash);
    if (head == "nodes") {
        const std::size_t next = path.find('/', slash + 1);
        return path.substr(slash + 1, next == std::string::npos ? std::string::npos : next - slash - 1);
    }
    return head;
}

// The roles listed for `key` in an attribution member (`{ "<name>": ["art", ...] }`).
std::vector<std::string> actorsOf(const nlohmann::json& attribution, const char* member_, const std::string& key) {
    std::vector<std::string> out;
    const nlohmann::json& m = member(attribution, member_);
    if (!m.is_object()) {
        return out;
    }
    const auto it = m.find(key);
    if (it == m.end() || !it->is_array()) {
        return out;
    }
    for (const nlohmann::json& a : *it) {
        if (a.is_string() && std::find(out.begin(), out.end(), a.get<std::string>()) == out.end()) {
            out.push_back(a.get<std::string>());
        }
    }
    return out;
}

void addActors(std::vector<std::string>& into, const std::vector<std::string>& more) {
    for (const std::string& a : more) {
        if (std::find(into.begin(), into.end(), a) == into.end()) {
            into.push_back(a);
        }
    }
}

// The attributed route whose `route` object matches `r` (source, target), else none.
std::vector<std::string> routeActors(const nlohmann::json& attribution, const nlohmann::json& r) {
    std::vector<std::string> out;
    const nlohmann::json& routes = member(attribution, "routes");
    if (!routes.is_array() || !r.is_object()) {
        return out;
    }
    for (const nlohmann::json& e : routes) {
        const nlohmann::json& route = member(e, "route");
        if (route.is_object() && route.value("source", std::string{}) == r.value("source", std::string{}) &&
            route.value("target", std::string{}) == r.value("target", std::string{}) &&
            route.value("component", -1) == r.value("component", -1)) {
            for (const nlohmann::json& a : member(e, "actors")) {
                if (a.is_string()) {
                    addActors(out, {a.get<std::string>()});
                }
            }
            break;
        }
    }
    return out;
}

} // namespace

std::vector<ChangeGroup> groupAffected(const nlohmann::json& affected) {
    std::vector<ChangeGroup> out;
    const nlohmann::json& attribution = member(affected, "attribution");

    {
        ChangeGroup g{"Scene", {}, {}};
        const nlohmann::json& nodes = member(affected, "nodes");
        std::vector<std::string> parts;
        for (const auto& [key, sign] : {std::pair{"added", "+"}, std::pair{"removed", "-"}, std::pair{"changed", "~"}}) {
            const auto items = list(nodes, key);
            for (const nlohmann::json& n : items) {
                // A removed node is no longer there to select.
                g.rows.push_back({text(n), key, false, std::string(key) == "removed" ? std::string{} : text(n), false,
                                  actorsOf(attribution, "nodes", text(n))});
            }
            if (!items.empty()) {
                parts.push_back(fmt::format("{}{}", sign, plural(items.size(), "node", "nodes")));
            }
        }
        if (!g.rows.empty()) {
            g.summary = fmt::format("{}", fmt::join(parts, ", "));
            out.push_back(std::move(g));
        }
    }
    {
        ChangeGroup g{"Look", {}, {}};
        const nlohmann::json& params = member(affected, "parameters");
        std::map<std::string, std::size_t> byOwner;
        std::map<std::string, bool> ownerIsNode;
        std::map<std::string, std::vector<std::string>> ownerActors;
        std::vector<std::string> order;
        std::size_t total = 0;
        for (const char* key : {"changed", "added", "removed"}) {
            for (const nlohmann::json& p : list(params, key)) {
                const std::string o = owner(text(p));
                ownerIsNode[o] = ownerIsNode[o] || isNodePath(text(p));
                addActors(ownerActors[o], actorsOf(attribution, "parameters", text(p)));
                if (byOwner[o]++ == 0) {
                    order.push_back(o);
                }
                ++total;
            }
        }
        for (const std::string& o : order) {
            g.rows.push_back({o, plural(byOwner[o], "value", "values"), false, ownerIsNode[o] ? o : std::string{}, false,
                              ownerActors[o]});
        }
        if (total > 0) {
            g.summary = plural(total, "value", "values");
            out.push_back(std::move(g));
        }
    }
    {
        ChangeGroup g{"Reactivity", {}, {}};
        const nlohmann::json& routes = member(affected, "routes");
        std::vector<std::string> parts;
        for (const auto& [key, sign] : {std::pair{"added", "+"}, std::pair{"removed", "-"}, std::pair{"changed", "~"}}) {
            const auto items = list(routes, key);
            for (const nlohmann::json& r : items) {
                std::string label = r.is_object() ? fmt::format("{} -> {}", r.value("source", std::string{"?"}),
                                                                r.value("target", std::string{"?"}))
                                                  : text(r);
                if (r.is_object() && r.value("component", -1) >= 0) {
                    label += fmt::format(" [{}]", r.value("component", -1));
                }
                g.rows.push_back({std::move(label), key, false, {}, false, routeActors(attribution, r)});
            }
            if (!items.empty()) {
                parts.push_back(fmt::format("{}{}", sign, plural(items.size(), "route", "routes")));
            }
        }
        if (!g.rows.empty()) {
            g.summary = fmt::format("{}", fmt::join(parts, ", "));
            out.push_back(std::move(g));
        }
    }
    {
        ChangeGroup g{"Files", {}, {}};
        const nlohmann::json& files = member(affected, "files");
        for (const char* key : {"created", "replaced", "overwritten", "deleted"}) {
            for (const nlohmann::json& f : list(files, key)) {
                const std::string k = key;
                g.rows.push_back({text(f), k, k == "overwritten", {}, false, actorsOf(attribution, "files", text(f))});
            }
        }
        if (!g.rows.empty()) {
            g.summary = plural(g.rows.size(), "file", "files");
            out.push_back(std::move(g));
        }
    }
    {
        ChangeGroup g{"Renders", {}, {}};
        for (const nlohmann::json& j : list(affected, "jobs")) {
            g.rows.push_back({text(j), "job", false, {}, false, actorsOf(attribution, "jobs", text(j))});
        }
        if (!g.rows.empty()) {
            g.summary = plural(g.rows.size(), "job", "jobs");
            out.push_back(std::move(g));
        }
    }
    return out;
}

namespace {

std::string roleLabel(const std::string& role) {
    if (role == "unattributed") {
        return "Unattributed";
    }
    if (role == "avgen" || role == "orchestrator" || role == "assistant" || role.empty()) {
        return "Orchestrator";
    }
    std::string out = role;
    out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

// One key per distinct actor: the orchestrator's three spellings are one.
std::string roleKey(const std::string& role) {
    return roleLabel(role) == "Orchestrator" ? std::string("avgen") : role;
}

int roleRank(const std::string& key) {
    return key == "art" ? 0 : key == "engine" ? 1 : key == "avgen" ? 2 : key == "unattributed" ? 4 : 3;
}

} // namespace

std::vector<AgentChip> agentChips(const std::vector<ChangeGroup>& groups) {
    std::map<std::string, std::size_t> counts;
    std::size_t rows = 0;
    bool anyOther = false;
    for (const ChangeGroup& g : groups) {
        for (const ChangeRow& r : g.rows) {
            ++rows;
            std::set<std::string> seen;
            for (const std::string& a : r.actors) {
                const std::string k = roleKey(a);
                if (seen.insert(k).second) {
                    ++counts[k];
                    anyOther = anyOther || k != "avgen";
                }
            }
        }
    }
    if (counts.empty() || !anyOther) {
        return {};
    }
    std::vector<AgentChip> out{{"", "All", rows}};
    std::vector<std::pair<std::string, std::size_t>> ordered(counts.begin(), counts.end());
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return roleRank(a.first) < roleRank(b.first);
    });
    for (const auto& [k, n] : ordered) {
        out.push_back({k, roleLabel(k), n});
    }
    return out;
}

AttributionTally attributionTally(const std::vector<ChangeGroup>& groups) {
    AttributionTally t;
    for (const ChangeGroup& g : groups) {
        for (const ChangeRow& r : g.rows) {
            ++t.rows;
            if (r.actors.empty() || std::any_of(r.actors.begin(), r.actors.end(),
                                                [](const std::string& a) { return a == "unattributed"; })) {
                ++t.unattributed;
            }
        }
    }
    return t;
}

std::vector<ChangeGroup> filterByAgent(const std::vector<ChangeGroup>& groups, std::string_view role) {
    if (role.empty()) {
        return groups;
    }
    std::vector<ChangeGroup> out;
    for (const ChangeGroup& g : groups) {
        ChangeGroup kept{g.name, {}, {}};
        for (const ChangeRow& r : g.rows) {
            if (std::any_of(r.actors.begin(), r.actors.end(), [&](const std::string& a) { return roleKey(a) == role; })) {
                kept.rows.push_back(r);
            }
        }
        if (!kept.rows.empty()) {
            kept.summary = plural(kept.rows.size(), "change", "changes");
            out.push_back(std::move(kept));
        }
    }
    return out;
}

std::string actorWords(const std::vector<std::string>& actors) {
    std::vector<std::string> keys;
    for (const std::string& a : actors) {
        const std::string k = roleKey(a);
        if (std::find(keys.begin(), keys.end(), k) == keys.end()) {
            keys.push_back(k);
        }
    }
    std::stable_sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return roleRank(a) < roleRank(b); });
    std::string out;
    for (const std::string& k : keys) {
        std::string w = k == "avgen" ? std::string("ORCH") : k;
        for (char& c : w) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        out += (out.empty() ? "" : " + ") + w;
    }
    return out;
}

void resolveNodes(std::vector<ChangeGroup>& groups, const std::function<bool(const std::string&)>& exists) {
    for (ChangeGroup& g : groups) {
        for (ChangeRow& r : g.rows) {
            if (!r.node.empty() && exists && !exists(r.node)) {
                r.gone = true;
                r.detail += ", now removed"; // "3 values, now removed", "added, now removed"
            }
        }
    }
}

RowPointer rowPointer(const ChangeGroup& group, const ChangeRow& row,
                      const std::function<std::optional<std::size_t>(const std::string&)>& nodeIndex) {
    const auto nodePointer = [&]() -> RowPointer {
        if (row.node.empty() || row.gone || !nodeIndex) {
            return {};
        }
        const std::optional<std::size_t> i = nodeIndex(row.node);
        return i ? RowPointer{"scene", fmt::format("/nodes/{}", *i)} : RowPointer{};
    };
    if (group.name == "Scene") {
        return nodePointer();
    }
    if (group.name == "Look") {
        if (!row.node.empty()) {
            return nodePointer();
        }
        if (row.label == "scene" || row.label == "env") {
            return {"scene", "/environment"};
        }
        if (row.label == "lights") {
            return {"scene", "/lights"};
        }
        if (row.label == "camera") {
            return {"scene", "/camera"};
        }
        return {};
    }
    if (group.name == "Reactivity") {
        return {"project", "/routes"};
    }
    return {};
}

} // namespace avgen::ui::workspace
