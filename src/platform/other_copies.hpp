#pragma once

namespace avgen::platform {

// Whether another copy of AV Gen of this person's is running: Studio or its command line, of any version. A relay that only
// passes messages on to a Studio does not count. True when it cannot be told.
[[nodiscard]] bool otherCopyRunning();

} // namespace avgen::platform
