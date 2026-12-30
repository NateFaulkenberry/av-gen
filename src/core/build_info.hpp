#pragma once

// Which commit this program was built from (ADR-3415). build_info.cpp is the only file that includes the generated
// header, so a new commit recompiles that one small file and links again.

namespace avgen::build {

[[nodiscard]] const char* version();  // "0.3.142", or "0.3.142+local" and the like (cmake/GitRevision.cmake)
[[nodiscard]] const char* revision(); // 12 characters, or "unknown"
[[nodiscard]] const char* branch();
[[nodiscard]] const char* date();     // the commit's day, "2026-12-30", or empty
[[nodiscard]] const char* type();     // Release, Debug, ...
[[nodiscard]] bool dirty();           // tracked files had uncommitted changes

} // namespace avgen::build
