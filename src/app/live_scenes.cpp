#include "app/live_scenes.hpp"

#include "params/parameter_set.hpp"

#include <algorithm>

namespace avgen::app {

namespace {

// Attack and release are multipliers: carried as a ratio. The rest are 0..1 positions: carried as a difference.
bool ratio(std::size_t i) {
    return i >= 3;
}

} // namespace

int steppedLiveScene(int current, int delta, int count) {
    if (count <= 0) {
        return -1;
    }
    if (current < 0 || current >= count) {
        return delta >= 0 ? 0 : count - 1;
    }
    return ((current + delta) % count + count) % count;
}

int liveSceneForProgram(int program, int count) {
    return count > 0 && program >= 0 ? program % count : -1;
}

std::optional<ResponseCarry> captureResponse(const params::ParameterSet& params) {
    ResponseCarry carry;
    for (std::size_t i = 0; i < kResponseParameterPaths.size(); ++i) {
        const params::IParameter* p = params.find(kResponseParameterPaths[i]);
        if (p == nullptr) {
            return std::nullopt;
        }
        const float base = p->baseComponent(0);
        const float def = p->defaultComponent(0);
        carry.offset[i] = ratio(i) ? (def > 1e-6f ? base / def : 1.0f) : base - def;
    }
    return carry;
}

void applyResponse(const ResponseCarry& carry, params::ParameterSet& params) {
    for (std::size_t i = 0; i < kResponseParameterPaths.size(); ++i) {
        params::IParameter* p = params.find(kResponseParameterPaths[i]);
        if (p == nullptr) {
            continue;
        }
        const float def = p->defaultComponent(0);
        const float v = ratio(i) ? def * carry.offset[i] : def + carry.offset[i];
        p->setBaseComponent(0, std::clamp(v, p->hardMin(0), p->hardMax(0)));
    }
}

} // namespace avgen::app
