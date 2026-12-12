#pragma once

// The API level Studio's UI was written for (ADR-2261; plan section 8 rule 1, readiness section 5a: "refuse an API
// level it was not written for").
//
// The UI binds field names through typed views (views.hpp). A level it was not written for may have renamed or
// removed one, so the shell shows a blocking banner instead of running against it. Today that is level 4 only: it
// replaced level 3 in the commit that cut camera.frame_node (Studio never called it), with the tool ids regenerated beside it.
// Earlier levels are not kept (no compatibility shims).

#include <array>
#include <string>

namespace avgen::ui::session {

inline constexpr std::array<int, 1> kUiApiLevels = {4};

struct ApiLevelCheck {
    bool accepted = false;
    int engineLevel = 0;
    std::string message; // empty when accepted; otherwise the banner's text
};

[[nodiscard]] inline ApiLevelCheck checkApiLevel(int engineLevel) {
    ApiLevelCheck c;
    c.engineLevel = engineLevel;
    for (const int level : kUiApiLevels) {
        c.accepted = c.accepted || level == engineLevel;
    }
    if (!c.accepted) {
        std::string levels;
        for (const int level : kUiApiLevels) {
            levels += (levels.empty() ? "" : ", ") + std::to_string(level);
        }
        c.message = "This Studio was written for engine API level " + levels + ", and the engine reports level " +
                    std::to_string(engineLevel) + ". Its panels would read fields that may have changed, so they are " +
                    "switched off. Build Studio and the engine from the same revision.";
    }
    return c;
}

} // namespace avgen::ui::session
