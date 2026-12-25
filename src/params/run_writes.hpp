#pragma once

// What the piece writes over as it plays (ADR-3276).
//
// A cue, a scene state and a staging scenario write parameter *bases*: the same values the author sets and a save
// records. So each write keeps what it wrote over (`authored`) and what it left (`last`), and a document is written with
// the authored value. A component that no longer holds `last` was set by somebody since: that value is theirs.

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
    void keep(std::string_view path) { writes_.erase(std::string(path)); }
    void clear() { writes_.clear(); }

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
            for (const auto& [path, write] : writes.writes_) {
                IParameter* p = params.find(path);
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
        ~Authored() {
            for (const auto& [path, values] : run_) {
                if (IParameter* p = params_.find(path); p != nullptr) {
                    setBaseOf(*p, values);
                }
            }
        }
        [[nodiscard]] bool changed() const { return !run_.empty(); }
        Authored(const Authored&) = delete;
        Authored& operator=(const Authored&) = delete;

    private:
        ParameterSet& params_;
        std::vector<std::pair<std::string, std::vector<float>>> run_;
    };

private:
    std::map<std::string, std::shared_ptr<RunWrite>> writes_;
};

} // namespace avgen::params
