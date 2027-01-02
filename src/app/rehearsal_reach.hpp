#pragma once

// ADR-3456: what a played key or knob can reach. A control rarely drives a parameter by itself: it feeds a calculated
// signal, a gate, a macro or a route's depth, and those feed others, sometimes in a loop. This follows all of them, so
// that a rehearsal judges a control by everything it drives, and says "changes nothing" only of one that drives nothing.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::params {
struct ModRoute;
}
namespace avgen::signals {
class SourceRack;
}

namespace avgen::app {

// What plays a signal directly: "macro.", "control.", "notes." and "chord.".
[[nodiscard]] bool playedSignal(const std::string& name);

class ControlReach {
public:
    struct Reached {
        std::set<std::size_t> routes; // by index: those whose source or depth is a signal the control reaches
        std::set<std::size_t> own;    // routes that read one of the control's own signals straight
        bool elsewhere = false;       // something that is no route or source reads one of those signals
        [[nodiscard]] bool any() const { return elsewhere || !routes.empty(); }
    };

    // `documents`: the project and its scene as saved, read for whatever else names a signal (a state's trigger, a
    // palette's advance). What a route or a source reads is taken from `routes` and `rack`.
    ControlReach(const std::vector<params::ModRoute>& routes, const signals::SourceRack& rack,
                 const std::vector<nlohmann::json>& documents);

    // From signals ("control.x", "macro.y"), parameters a mapping writes ("sources/lfo/rate"), and, with `notes`, the note
    // signals every key feeds. A route that reads a played signal straight, with no gate that the control moves, is not
    // in `routes`: the rehearsal judges those by themselves.
    [[nodiscard]] Reached from(const std::vector<std::string>& signals, const std::vector<std::string>& parameters,
                               bool notes) const;

private:
    struct Into {
        std::vector<std::size_t> depths;  // routes whose depth it is
        std::vector<std::size_t> sources; // routes it is the source of
        std::vector<std::string> signals; // what sources make of it
    };
    [[nodiscard]] std::vector<std::string> madeBy(const std::string& parameter) const;

    std::map<std::string, Into, std::less<>> into_;
    struct Target {
        std::vector<std::string> made; // the signals a route into a macro or a source's setting moves
        bool settingOnly = false;      // and it shows nothing by itself: what reads those signals does
    };
    std::vector<Target> targets_; // by route
    std::map<std::string, std::vector<std::string>, std::less<>> settings_;  // "sources/<name>/" -> its signals
    std::map<std::string, std::vector<std::string>, std::less<>> published_; // a parameter -> the signals that publish it
    std::set<std::string, std::less<>> elsewhere_;
};

} // namespace avgen::app
