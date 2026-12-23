#include "music/types.hpp"

namespace avgen::music {

const char* valueKindName(ValueKind kind) {
    switch (kind) {
    case ValueKind::Measured: return "measured";
    case ValueKind::Estimated: return "estimated";
    case ValueKind::Model: return "model";
    case ValueKind::Stated: return "stated";
    case ValueKind::Default: return "default";
    }
    return "estimated";
}

} // namespace avgen::music
