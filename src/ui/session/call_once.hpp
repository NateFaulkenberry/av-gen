#pragma once

// One tool call as one undo entry (G-9): `transaction.begin`, the call, `transaction.commit`, through the same
// `GestureTransaction` every continuous control uses. False with `why` (the engine's words) when anything refused.

#include "ui/session/gesture_transaction.hpp"

#include <string>

namespace avgen::ui::session {

inline bool callOnce(SessionClient& client, const std::string& label, const ToolId& tool, const nlohmann::json& args,
                     std::string& why) {
    GestureTransaction g(client, label);
    if (!g.begin()) {
        why = g.error() ? g.error()->message : std::string("refused");
        return false;
    }
    g.set(tool, args, label);
    const api::CallResult done = g.commit();
    if (!done.success) {
        why = done.error ? done.error->message : std::string("refused");
        return false;
    }
    if (g.error()) {
        why = g.error()->message;
        return false;
    }
    return true;
}

} // namespace avgen::ui::session
