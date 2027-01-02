#include "app/rehearsal_reach.hpp"

#include "params/modulation.hpp"
#include "signals/publish_source.hpp"
#include "signals/source.hpp"

#include <algorithm>

namespace avgen::app {

using nlohmann::json;

namespace {

constexpr std::string_view kMacros = "macros/";

// Every text in `j`, but not inside an entry that is multiplied by nothing.
void texts(const json& j, std::vector<std::string>& out) {
    if (j.is_string()) {
        out.push_back(j.get<std::string>());
    } else if (j.is_array()) {
        for (const json& e : j) {
            texts(e, out);
        }
    } else if (j.is_object()) {
        for (const char* factor : {"amount", "weight"}) {
            if (const auto f = j.find(factor); f != j.end() && f->is_number() && f->get<double>() == 0.0) {
                return;
            }
        }
        // A depth that is the same at both ends does not follow its signal.
        const bool flat = j.contains("depthSource") && j.value("depthMin", json(0.0)) == j.value("depthMax", json(1.0));
        for (const auto& [key, value] : j.items()) {
            if (!(flat && key == "depthSource")) {
                texts(value, out);
            }
        }
    }
}

// The same, outside what `ControlReach` reads for itself: the routes, the sources and the control mappings.
void elsewhereTexts(const json& j, std::set<std::string, std::less<>>& out) {
    if (j.is_string()) {
        out.insert(j.get<std::string>());
    } else if (j.is_array()) {
        for (const json& e : j) {
            elsewhereTexts(e, out);
        }
    } else if (j.is_object()) {
        // A state's trigger names a macro by its knob alone.
        if (j.value("kind", json()) == json("macro") && j.contains("signal") && j["signal"].is_string()) {
            out.insert("macro." + j["signal"].get<std::string>());
        }
        for (const auto& [key, value] : j.items()) {
            if (key != "routes" && key != "sources" && key != "control") {
                elsewhereTexts(value, out);
            }
        }
    }
}

} // namespace

bool playedSignal(const std::string& name) {
    return name.starts_with("macro.") || name.starts_with("control.") || name.starts_with("notes.") ||
           name.starts_with("chord.");
}

ControlReach::ControlReach(const std::vector<params::ModRoute>& routes, const signals::SourceRack& rack,
                           const std::vector<json>& documents) {
    for (const json& d : documents) {
        elsewhereTexts(d, elsewhere_);
    }
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (r.fromEntity || r.fromGraph || r.fromMacro) {
            elsewhere_.erase(r.source); // the scene's own text for it is this route
        }
        if (!r.enabled || r.amount == 0.0f) {
            continue;
        }
        into_[r.source].sources.push_back(i);
        if (!r.depthSource.empty() && r.depthMin != r.depthMax) {
            into_[r.depthSource].depths.push_back(i);
        }
    }
    const auto feeds = [this](const json& from, const std::vector<std::string>& made) {
        std::vector<std::string> read;
        texts(from, read);
        for (const std::string& name : read) {
            auto& list = into_[name].signals;
            list.insert(list.end(), made.begin(), made.end());
        }
    };
    for (const auto& source : rack.sources()) {
        const std::vector<std::string> made = source->outputs();
        const json settings = source->settingsToJson();
        settings_["sources/" + source->name() + "/"] = made;
        if (source->kind() == "interpret") { // one source, many signals: each of its own inputs
            for (const json& m : settings.value("mappings", json::array())) {
                feeds(m, {"visual." + m.value("name", std::string{})});
            }
        } else if (source->kind() == "publish") {
            for (const json& p : settings.value("parameters", json::array())) {
                if (p.is_string()) {
                    const std::string name = signals::PublishSource::signalName(p.get<std::string>());
                    auto& list = published_[p.get<std::string>()];
                    for (const std::string& m : made) {
                        if (m == name || m.starts_with(name + ".")) {
                            list.push_back(m);
                        }
                    }
                }
            }
        } else if (source->kind() != "macro") {
            feeds(settings, made);
        }
    }
    for (const params::ModRoute& r : routes) {
        targets_.push_back({madeBy(r.target), r.target.starts_with(kMacros) || r.target.starts_with("sources/")});
    }
}

std::vector<std::string> ControlReach::madeBy(const std::string& parameter) const {
    std::vector<std::string> out;
    if (parameter.starts_with(kMacros)) {
        out.push_back("macro." + parameter.substr(kMacros.size()));
    }
    for (const auto& [prefix, made] : settings_) {
        if (parameter.starts_with(prefix)) {
            out.insert(out.end(), made.begin(), made.end());
        }
    }
    if (const auto p = published_.find(parameter); p != published_.end()) {
        out.insert(out.end(), p->second.begin(), p->second.end());
    }
    return out;
}

ControlReach::Reached ControlReach::from(const std::vector<std::string>& signals, const std::vector<std::string>& parameters,
                                         bool notes) const {
    Reached out;
    std::set<std::string> seen(signals.begin(), signals.end());
    for (const std::string& p : parameters) {
        for (std::string& s : madeBy(p)) {
            seen.insert(std::move(s));
        }
    }
    if (notes) {
        const auto add = [&](const std::string& name) {
            if (name.starts_with("notes.") || name.starts_with("chord.")) {
                seen.insert(name);
            }
        };
        for (const auto& [name, into] : into_) {
            add(name);
        }
        std::for_each(elsewhere_.begin(), elsewhere_.end(), add);
    }
    const std::set<std::string> played = seen;
    std::vector<std::string> next(seen.begin(), seen.end());
    const auto reach = [&](const std::string& s) {
        if (seen.insert(s).second) { // once each, so a loop ends
            next.push_back(s);
        }
    };
    while (!next.empty()) {
        const std::string name = std::move(next.back());
        next.pop_back();
        out.elsewhere = out.elsewhere || elsewhere_.contains(name);
        const auto it = into_.find(name);
        if (it == into_.end()) {
            continue;
        }
        const auto through = [&](std::size_t route, bool judgedByItself) {
            const Target& target = targets_[route];
            std::for_each(target.made.begin(), target.made.end(), reach);
            if (judgedByItself) {
                out.own.insert(route);
            } else if (!target.settingOnly) {
                out.routes.insert(route);
            }
        };
        for (const std::size_t r : it->second.sources) {
            through(r, played.contains(name) && playedSignal(name));
        }
        for (const std::size_t r : it->second.depths) {
            through(r, false);
        }
        std::for_each(it->second.signals.begin(), it->second.signals.end(), reach);
    }
    return out;
}

} // namespace avgen::app
