#include "music/timeline.hpp"

namespace avgen::music {

std::span<const FeatureInfo> timelineFeatures() { return {}; }

Result<Timeline> songTimeline(const SongInput&, const TimelineRequest&) { return fail("not implemented"); }

} // namespace avgen::music
