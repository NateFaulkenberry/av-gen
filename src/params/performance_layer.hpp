#pragma once

// What is played while somebody else is editing (ADR-3342).
//
// While an agent works, MIDI and OSC write here and not to parameter bases. The frame's finals take these values over
// the base, so the picture still answers the keyboard, and everything that reads or records the project (a tool's read,
// a save, a rollback point, an undo step, a render's copy) sees the project without them.
//
// Newest wins: a base set after a value was played (an agent's write, or the person's own edit) replaces it on screen.
// At the end, knob positions become base values, except where the base was written while they were held apart. Keys
// still held are let go.

#include "params/parameter_set.hpp"
#include "params/run_writes.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace avgen::params {

class PerformanceLayer {
public:
    struct Result {
        std::size_t kept = 0;            // parameters that took the knob's position
        std::vector<std::string> theirs; // played, but written meanwhile: the written value stayed
    };

    [[nodiscard]] bool active() const { return active_; }

    // Keys held at this moment move here, and their bases go back to what the author set.
    void begin(ParameterSet& params, RunWrites& keys) {
        if (active_) {
            return;
        }
        active_ = true;
        entries_.clear();
        piece_.clear();
        start_.clear();
        for (const auto& [path, write] : keys.takeKeys()) {
            IParameter* p = params.find(path);
            if (p == nullptr || p->componentCount() != write->last.size()) {
                continue;
            }
            const std::vector<float> played = baseOf(*p);
            setBaseOf(*p, authoredOf(*p, write->authored, write->last));
            Entry& e = entry(*p);
            e.pressed = true;
            for (std::size_t c = 0; c < played.size(); ++c) {
                if (played[c] != p->baseComponent(c)) {
                    e.components[c].key = played[c];
                }
            }
        }
        for (const IParameter* p : params.ordered()) {
            if (p->flags().serialized) {
                start_.emplace(p->path(), baseOf(*p));
            }
        }
    }

    Result end(ParameterSet& params, RunWrites& keys) {
        Result result;
        if (!active_) {
            return result;
        }
        for (auto& [path, e] : entries_) {
            IParameter* p = params.find(path);
            if (p == nullptr || p->componentCount() != e.components.size()) {
                continue;
            }
            if (e.pressed) {
                keys.deadKey(path); // still held: its release writes nothing
            }
            const auto at = start_.find(path);
            const std::vector<float>& before = at != start_.end() && at->second.size() == e.components.size()
                                                   ? at->second
                                                   : e.first;
            bool kept = false;
            bool written = false;
            for (std::size_t c = 0; c < e.components.size(); ++c) {
                if (!e.knobbed[c]) {
                    continue;
                }
                if (p->baseComponent(c) != before[c]) {
                    written = true;
                } else if (e.components[c].knob) {
                    p->setBaseComponent(c, *e.components[c].knob);
                    kept = true;
                }
            }
            if (written) {
                result.theirs.push_back(path);
            } else if (kept) {
                ++result.kept;
            }
        }
        // What a live signal made the piece do carries on, as the piece's writes always do: saved as the author's.
        for (const auto& [path, played] : piece_) {
            IParameter* p = params.find(path);
            if (p == nullptr || p->componentCount() != played.value.size() || baseOf(*p) != played.seen) {
                continue;
            }
            const std::shared_ptr<RunWrite> write = keys.before(*p);
            setBaseOf(*p, played.value);
            write->last = baseOf(*p);
        }
        entries_.clear();
        piece_.clear();
        start_.clear();
        active_ = false;
        return result;
    }

    // Another project or scene: nothing played so far applies to it.
    void restart(ParameterSet& params) {
        entries_.clear();
        piece_.clear();
        start_.clear();
        for (const IParameter* p : params.ordered()) {
            if (p->flags().serialized) {
                start_.emplace(p->path(), baseOf(*p));
            }
        }
    }

    // Nothing has been played on a parameter since it began.
    [[nodiscard]] bool empty() const { return entries_.empty() && piece_.empty(); }

    // A knob, an OSC position or a key was played on a parameter since it began, whether or not it still shows.
    [[nodiscard]] bool played() const { return !entries_.empty(); }

    // Something played is over the project now: a key or a pedalled note held, a knob left turned, or what a live
    // signal made the piece do. A key played and let go leaves its entry and holds nothing.
    [[nodiscard]] bool holding() const {
        return !piece_.empty() || std::any_of(entries_.begin(), entries_.end(), [](const auto& e) {
            return std::any_of(e.second.components.begin(), e.second.components.end(),
                               [](const Component& c) { return c.key || c.knob; });
        });
    }

    // Runs one step of the piece (its scene states) while somebody plays it. `update` sees and writes bases; what it
    // writes of its own accord (`byItself` afterwards) stays here and the bases go back to the project's.
    template <class Update, class ByItself>
    void playPiece(ParameterSet& params, const std::vector<std::string>& paths, const Update& update,
                   const ByItself& byItself) {
        struct Step {
            IParameter* param;
            std::vector<float> clean;
            std::vector<float> shown;
        };
        std::vector<Step> steps;
        for (const std::string& path : paths) {
            IParameter* p = params.find(path);
            if (p == nullptr) {
                continue;
            }
            Step step{p, baseOf(*p), baseOf(*p)};
            if (const auto it = piece_.find(path); it != piece_.end() && it->second.seen == step.clean) {
                step.shown = it->second.value;
                setBaseOf(*p, step.shown);
            }
            steps.push_back(std::move(step));
        }
        update();
        const bool own = byItself();
        for (const Step& step : steps) {
            const std::vector<float> after = baseOf(*step.param);
            if (!own && after != step.shown) {
                piece_.erase(step.param->path()); // somebody's own pick of a state: that is an edit
                continue;
            }
            if (own && after != step.clean) {
                piece_[step.param->path()] = Piece{after, step.clean};
            } else if (own) {
                piece_.erase(step.param->path());
            }
            setBaseOf(*step.param, step.clean);
        }
    }

    // What a mapping reads: what was played over what the project holds.
    [[nodiscard]] float read(const IParameter& p, std::size_t c) const {
        if (const auto it = entries_.find(p.path()); it != entries_.end() && c < it->second.components.size()) {
            const Component& held = it->second.components[c];
            if (held.seen == p.baseComponent(c)) {
                if (held.key) {
                    return *held.key;
                }
                if (held.knob) {
                    return *held.knob;
                }
            }
        }
        return p.baseComponent(c);
    }

    void write(const IParameter& p, std::size_t c, float value) {
        Entry& e = entry(p);
        if (c >= e.components.size()) {
            return;
        }
        Component& held = e.components[c];
        supersede(held, p.baseComponent(c));
        const float v = std::clamp(value, p.hardMin(c), p.hardMax(c));
        if (e.pressed) {
            held.key = v;
        } else {
            held.knob = v;
            e.knobbed[c] = true;
        }
    }

    // A held note: what a mapping writes from here to keyUp is let go with the key.
    void keyDown(const IParameter& p) { entry(p).pressed = true; }
    void keyUp(const std::string& path) {
        if (const auto it = entries_.find(path); it != entries_.end()) {
            it->second.pressed = false;
            for (Component& c : it->second.components) {
                c.key.reset();
            }
        }
    }

    // After the finals were reset to the bases.
    void apply(ParameterSet& params) {
        for (const auto& [path, played] : piece_) {
            IParameter* p = params.find(path);
            if (p != nullptr && p->componentCount() == played.value.size() && baseOf(*p) == played.seen) {
                for (std::size_t c = 0; c < played.value.size(); ++c) {
                    p->setFinalComponent(c, played.value[c]);
                }
            }
        }
        for (auto& [path, e] : entries_) {
            IParameter* p = params.find(path);
            if (p == nullptr || p->componentCount() != e.components.size()) {
                continue;
            }
            for (std::size_t c = 0; c < e.components.size(); ++c) {
                Component& held = e.components[c];
                supersede(held, p->baseComponent(c));
                if (held.key) {
                    p->setFinalComponent(c, *held.key);
                } else if (held.knob) {
                    p->setFinalComponent(c, *held.knob);
                }
            }
        }
    }

    // ADR-3397: parameters whose colour follows the chord played, written by the harmony and not kept here.
    std::vector<std::string> coloured;

    [[nodiscard]] bool holds(const std::string& path) const {
        if (std::find(coloured.begin(), coloured.end(), path) != coloured.end()) {
            return true;
        }
        const auto it = entries_.find(path);
        return it != entries_.end() && std::any_of(it->second.components.begin(), it->second.components.end(),
                                                   [](const Component& c) { return c.key || c.knob; });
    }

private:
    struct Component {
        std::optional<float> knob;
        std::optional<float> key;
        float seen = 0.0f; // the base when this was played
    };
    struct Entry {
        std::vector<Component> components;
        std::vector<bool> knobbed; // a position was played on it, whether or not it is still on screen
        std::vector<float> first;  // the base when first played (a parameter made since the start)
        bool pressed = false;
    };

    static void supersede(Component& held, float base) {
        if (base != held.seen) {
            held.knob.reset();
            held.key.reset();
            held.seen = base;
        }
    }

    Entry& entry(const IParameter& p) {
        Entry& e = entries_[p.path()];
        if (e.components.size() != p.componentCount()) {
            e = Entry{};
            e.components.resize(p.componentCount());
            e.knobbed.assign(p.componentCount(), false);
            e.first = baseOf(p);
            for (std::size_t c = 0; c < e.components.size(); ++c) {
                e.components[c].seen = e.first[c];
            }
        }
        return e;
    }

    struct Piece {
        std::vector<float> value;
        std::vector<float> seen; // the base it was made over
    };

    bool active_ = false;
    std::map<std::string, Piece> piece_;
    std::map<std::string, Entry> entries_;
    std::map<std::string, std::vector<float>> start_;
};

} // namespace avgen::params
