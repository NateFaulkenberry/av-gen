#include "ui/workspace/change_set_logic.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <map>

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

} // namespace

std::vector<ChangeGroup> groupAffected(const nlohmann::json& affected) {
    std::vector<ChangeGroup> out;

    {
        ChangeGroup g{"Scene", {}, {}};
        const nlohmann::json& nodes = member(affected, "nodes");
        std::vector<std::string> parts;
        for (const auto& [key, sign] : {std::pair{"added", "+"}, std::pair{"removed", "-"}, std::pair{"changed", "~"}}) {
            const auto items = list(nodes, key);
            for (const nlohmann::json& n : items) {
                // A removed node is no longer there to select.
                g.rows.push_back({text(n), key, false, std::string(key) == "removed" ? std::string{} : text(n), false});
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
        std::vector<std::string> order;
        std::size_t total = 0;
        for (const char* key : {"changed", "added", "removed"}) {
            for (const nlohmann::json& p : list(params, key)) {
                const std::string o = owner(text(p));
                ownerIsNode[o] = ownerIsNode[o] || isNodePath(text(p));
                if (byOwner[o]++ == 0) {
                    order.push_back(o);
                }
                ++total;
            }
        }
        for (const std::string& o : order) {
            g.rows.push_back({o, plural(byOwner[o], "value", "values"), false, ownerIsNode[o] ? o : std::string{}, false});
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
                g.rows.push_back({std::move(label), key, false});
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
                g.rows.push_back({text(f), k, k == "overwritten"});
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
            g.rows.push_back({text(j), "job", false});
        }
        if (!g.rows.empty()) {
            g.summary = plural(g.rows.size(), "job", "jobs");
            out.push_back(std::move(g));
        }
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
