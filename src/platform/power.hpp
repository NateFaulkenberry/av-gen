#pragma once

#include "platform/power_policy.hpp"

#include <memory>

namespace avgen::platform {

// The real assertions. Main thread; SDL video must be up for the screen saver calls.
[[nodiscard]] std::unique_ptr<PowerHost> makePowerHost();

} // namespace avgen::platform
