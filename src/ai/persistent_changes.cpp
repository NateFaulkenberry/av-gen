#include "ai/persistent_changes.hpp"

#include <fmt/format.h>

namespace avgen::ai {

using nlohmann::json;

std::string shortValue(const json& v) {
    if (v.is_null()) {
        return "(none)";
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "on" : "off";
    }
    if (v.is_number_integer()) {
        return std::to_string(v.get<long long>());
    }
    if (v.is_number()) {
        return fmt::format("{:.4g}", v.get<double>());
    }
    if (v.is_string()) {
        return "\"" + v.get<std::string>() + "\"";
    }
    if (v.is_array() && v.size() <= 4) {
        std::string out = "[";
        for (std::size_t i = 0; i < v.size(); ++i) {
            out += (i == 0 ? "" : ", ") + shortValue(v[i]);
        }
        return out + "]";
    }
    return v.is_array() ? fmt::format("[{} values]", v.size()) : std::string("(changed)");
}

namespace {

void add(json& out, const char* kind, const std::string& target, const std::string& text, const json& before = nullptr,
         const json& after = nullptr) {
    json c{{"kind", kind}, {"target", target}, {"text", text}};
    if (!before.is_null() || !after.is_null()) {
        c["before"] = before;
        c["after"] = after;
    }
    out.push_back(std::move(c));
}

std::string routeName(const json& r) {
    std::string name = r.value("source", std::string{}) + " -> " + r.value("target", std::string{});
    const int component = r.value("component", -1);
    return component >= 0 ? name + fmt::format(" [{}]", component) : name;
}

} // namespace

json persistentChanges(const json& affected) {
    json out = json::array();
    if (!affected.is_object()) {
        return out;
    }
    if (const auto values = affected.find("values"); values != affected.end() && values->is_array()) {
        for (const json& v : *values) {
            const std::string target = v.value("target", std::string{});
            const json before = v.contains("before") ? v["before"] : json(nullptr);
            const json after = v.contains("after") ? v["after"] : json(nullptr);
            add(out, "parameter", target, fmt::format("{} {} -> {}", target, shortValue(before), shortValue(after)),
                before, after);
        }
    }
    if (const auto p = affected.find("parameters"); p != affected.end() && p->is_object()) {
        // Parameters that were added or removed carry no before/after; a changed one without a reading (a block that
        // omitted `values`) is named all the same.
        for (const auto& [key, verb] : {std::pair<const char*, const char*>{"added", "added"}, {"removed", "removed"}}) {
            for (const json& path : p->value(key, json::array())) {
                add(out, "parameter", path.get<std::string>(), fmt::format("{} {}", path.get<std::string>(), verb));
            }
        }
        if (!affected.contains("values")) {
            for (const json& path : p->value("changed", json::array())) {
                add(out, "parameter", path.get<std::string>(), fmt::format("{} changed", path.get<std::string>()));
            }
        }
    }
    if (const auto r = affected.find("routes"); r != affected.end() && r->is_object()) {
        for (const char* verb : {"added", "removed", "changed"}) {
            for (const json& route : r->value(verb, json::array())) {
                add(out, "route", routeName(route), fmt::format("route {} {}", routeName(route), verb));
            }
        }
    }
    if (const auto n = affected.find("nodes"); n != affected.end() && n->is_object()) {
        for (const char* verb : {"added", "removed", "changed"}) {
            for (const json& name : n->value(verb, json::array())) {
                add(out, "node", name.get<std::string>(), fmt::format("node '{}' {}", name.get<std::string>(), verb));
            }
        }
    }
    if (const auto d = affected.find("domains"); d != affected.end() && d->is_array()) {
        for (const json& domain : *d) {
            const std::string name = domain.get<std::string>();
            if (name == "timeline" || name == "presets" || name == "sequence") {
                add(out, name.c_str(), name, fmt::format("the {} changed", name));
            }
        }
    }
    return out;
}

std::string persistentChangesFooter(const json& changes, std::size_t cap) {
    if (!changes.is_array() || changes.empty()) {
        return {};
    }
    std::string out =
        "\n\nWhat stays in the project after this request (undo the request to put it back, or ask me to):";
    std::size_t shown = 0;
    for (const json& c : changes) {
        if (shown == cap) {
            out += fmt::format("\n- and {} more", changes.size() - cap);
            break;
        }
        out += "\n- " + c.value("text", std::string{});
        ++shown;
    }
    return out;
}

} // namespace avgen::ai
