#pragma once

// project.export (ADR-3413): the Export for Sharing sheet's copy, for a client. The work is app/project_export; this is
// where it may go, the job, and what the answers say.

#include <filesystem>

namespace avgen::api {

// Where project.export puts a copy when the call names no place: beside the project, under its name and "(shared)", the
// first such name that is free. The place is AV Gen's, never the caller's.
[[nodiscard]] std::filesystem::path sharedCopyPlace(const std::filesystem::path& project);

} // namespace avgen::api
