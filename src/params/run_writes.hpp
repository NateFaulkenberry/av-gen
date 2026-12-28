#pragma once

// What the piece writes over as it plays (ADR-3276).
//
// A cue, a scene state and a staging scenario write parameter *bases*: the same values the author sets and a save
// records. So each write keeps what it wrote over (`authored`) and what it left (`last`), and a document is written with
// the authored value. A component that no longer holds `last` was set by somebody since: that value is theirs.
// A MIDI key held down writes a base the same way, for as long as it is held (ADR-3320). What somebody else writes while
// it is held is theirs: the release leaves it alone.

#include "params/parameter_set.hpp"
#include "params/preset.hpp"

#include <nlohmann/json.hpp>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::params {

struct RunWrite {
    std::vector<float> authored;
    std::vector<float> last;
};

[[nodiscard]] inline std::vector<float> baseOf(const IParameter& param) {
    std::vector<float> out(param.componentCount());
    for (std::size_t c = 0; c < out.size(); ++c) {
        out[c] = param.baseComponent(c);
    }
    return out;
}

inline void setBaseOf(IParameter& param, const std::vector<float>& values) {
    for (std::size_t c = 0; c < values.size() && c < param.componentCount(); ++c) {
        param.setBaseComponent(c, values[c]);
    }
}

// The authored value of `param`, given what the run wrote over and what it left.
[[nodiscard]] inline std::vector<float> authoredOf(const IParameter& param, const std::vector<float>& authored,
                                                   const std::vector<float>& last) {
    std::vector<float> out = baseOf(param);
    for (std::size_t c = 0; c < out.size() && c < authored.size() && c < last.size(); ++c) {
        if (out[c] == last[c]) {
            out[c] = authored[c];
        }
    }
    return out;
}

class RunWrites {
public:
    // The record of a parameter about to be written, up to date with what somebody has set since the last write. The
    // writer stores what it leaves in `last`.
    std::shared_ptr<RunWrite> before(const IParameter& param) {
        std::shared_ptr<RunWrite>& write = writes_[param.path()];
        std::vector<float> now = baseOf(param);
        if (write == nullptr || write->last.size() != now.size()) {
            write = std::make_shared<RunWrite>(RunWrite{now, now});
        } else {
            write->authored = authoredOf(param, write->authored, write->last);
            write->last = std::move(now);
        }
        // Writing over a held key: what the author set is what the key's record has, not the pressed value.
        if (const auto key = keys_.find(param.path()); key != keys_.end()) {
            const RunWrite& held = *key->second;
            for (std::size_t c = 0; c < write->authored.size() && c < held.last.size() && c < held.authored.size(); ++c) {
                if (write->authored[c] == held.last[c]) {
                    write->authored[c] = held.authored[c];
                }
            }
        }
        return write;
    }
    // `apply` writes `preset` as part of the piece.
    template <class Apply>
    void write(ParameterSet& params, const Preset& preset, const Apply& apply) {
        std::vector<std::pair<const IParameter*, std::shared_ptr<RunWrite>>> written;
        for (const auto& [path, values] : preset.values) {
            if (const IParameter* p = params.find(path); p != nullptr) {
                written.emplace_back(p, before(*p));
            }
        }
        apply();
        for (const auto& [p, write] : written) {
            write->last = baseOf(*p);
        }
    }
    // What `path` holds is the author's from here on.
    void keep(std::string_view path) {
        writes_.erase(std::string(path));
        if (const auto it = keys_.find(std::string(path)); it != keys_.end()) {
            it->second->last.clear(); // a key still holding it: the release writes nothing
        }
    }
    // ADR-3339: the writes to `paths` are over: each parameter still holding what was written gets the author's value.
    template <class Paths>
    void putBack(ParameterSet& params, const Paths& paths) {
        for (const std::string& path : paths) {
            IParameter* p = params.find(path);
            for (auto* writes : {&keys_, &writes_}) {
                const auto it = writes->find(path);
                if (it == writes->end()) {
                    continue;
                }
                if (p != nullptr && p->componentCount() == it->second->last.size()) {
                    setBaseOf(*p, authoredOf(*p, it->second->authored, it->second->last));
                }
                writes->erase(it);
            }
        }
    }
    void clear() {
        writes_.clear();
        keys_.clear();
    }

    // A held key: `keyDown` before each write a press makes, `keyWrote` after every write a MIDI mapping makes while a key
    // holds the parameter, `keyUp` when the last one lets go. Kept apart from the run's writes: it is over at the release, and it
    // is no part of what `held` carries through the history.
    void keyDown(const IParameter& param) {
        std::shared_ptr<RunWrite>& write = keys_[param.path()];
        std::vector<float> now = baseOf(param);
        if (write == nullptr || write->last.size() != now.size()) {
            write = std::make_shared<RunWrite>(RunWrite{now, now});
        } else {
            write->authored = authoredOf(param, write->authored, write->last);
            write->last = std::move(now);
        }
    }
    // `component` -1: every component.
    void keyWrote(const IParameter& param, int component = -1) {
        const auto it = keys_.find(param.path());
        if (it == keys_.end() || it->second->last.size() != param.componentCount()) {
            return;
        }
        std::vector<float>& last = it->second->last;
        for (std::size_t c = 0; c < last.size(); ++c) {
            if (component < 0 || static_cast<std::size_t>(component) == c) {
                last[c] = param.baseComponent(c);
            }
        }
    }
    // Whether somebody who is not a MIDI mapping set this component since the key pressed it.
    [[nodiscard]] bool keyTaken(const IParameter& param, std::size_t component) const {
        const auto it = keys_.find(param.path());
        if (it == keys_.end()) {
            return false;
        }
        const std::vector<float>& last = it->second->last;
        return last.empty() || (component < last.size() && param.baseComponent(component) != last[component]);
    }
    [[nodiscard]] bool holdsKeys() const { return !keys_.empty(); }
    // The held keys' records, given up: for a performance layer that takes the keys over (ADR-3342).
    [[nodiscard]] std::map<std::string, std::shared_ptr<RunWrite>> takeKeys() { return std::exchange(keys_, {}); }
    // A key still held whose release is to write nothing.
    void deadKey(const std::string& path) { keys_[path] = std::make_shared<RunWrite>(); }
    void keyUp(const std::string& path) { keys_.erase(path); }

    // What `param` held before the keys now holding it were pressed; what it holds when none is.
    [[nodiscard]] std::vector<float> beneathKeys(const IParameter& param) const {
        const auto it = keys_.find(param.path());
        if (it == keys_.end() || it->second->last.size() != param.componentCount()) {
            return baseOf(param);
        }
        return authoredOf(param, it->second->authored, it->second->last);
    }

    // {path: what the author set} for every parameter that holds something else.
    [[nodiscard]] nlohmann::json held(const ParameterSet& params) const {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& [path, write] : writes_) {
            const IParameter* p = params.find(path);
            if (p == nullptr || p->componentCount() != write->last.size()) {
                continue;
            }
            if (std::vector<float> authored = authoredOf(*p, write->authored, write->last); authored != baseOf(*p)) {
                out[path] = std::move(authored);
            }
        }
        return out;
    }
    // The values of then are back in `params`: those `held` names are the piece's again, every other one the author's. The
    // records stay, since a cue on its way in writes through its own.
    void setHeld(const nlohmann::json& held, const ParameterSet& params) {
        for (const auto& [path, write] : writes_) {
            if (const IParameter* p = params.find(path); p != nullptr) {
                write->authored = write->last = baseOf(*p);
            }
        }
        for (const auto& [path, authored] : held.items()) {
            if (const IParameter* p = params.find(path); p != nullptr && authored.size() == p->componentCount()) {
                before(*p)->authored = authored.get<std::vector<float>>();
            }
        }
    }

    // While this lives, every parameter the run has written holds its authored value. By path: the parameters may be
    // registered again meanwhile.
    class Authored {
    public:
        Authored(const RunWrites& writes, ParameterSet& params) : params_(params) {
            apply(writes.keys_); // a key was pressed on top of whatever the run had written
            apply(writes.writes_);
        }
        // Held keys only: for a copy of the values that will be put back, which keeps what the piece has written.
        struct KeysOnly {};
        Authored(const RunWrites& writes, ParameterSet& params, KeysOnly /*tag*/) : params_(params) {
            apply(writes.keys_);
        }
        ~Authored() {
            for (auto it = run_.rbegin(); it != run_.rend(); ++it) {
                if (IParameter* p = params_.find(it->first); p != nullptr) {
                    setBaseOf(*p, it->second);
                }
            }
        }
        [[nodiscard]] bool changed() const { return !run_.empty(); }
        Authored(const Authored&) = delete;
        Authored& operator=(const Authored&) = delete;

    private:
        void apply(const std::map<std::string, std::shared_ptr<RunWrite>>& writes) {
            for (const auto& [path, write] : writes) {
                IParameter* p = params_.find(path);
                if (p == nullptr || p->componentCount() != write->last.size()) {
                    continue;
                }
                std::vector<float> now = baseOf(*p);
                const std::vector<float> authored = authoredOf(*p, write->authored, write->last);
                if (authored != now) {
                    run_.emplace_back(path, std::move(now));
                    setBaseOf(*p, authored);
                }
            }
        }

        ParameterSet& params_;
        std::vector<std::pair<std::string, std::vector<float>>> run_;
    };

private:
    std::map<std::string, std::shared_ptr<RunWrite>> writes_;
    std::map<std::string, std::shared_ptr<RunWrite>> keys_;
};

} // namespace avgen::params
