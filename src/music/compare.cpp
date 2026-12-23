#include "music/compare.hpp"

namespace avgen::music {

Result<StemComparison> compareStems(const SongInput&, const std::vector<std::string>&, TimeSpan, const CompareConfig&) {
    return fail("not implemented");
}

} // namespace avgen::music
