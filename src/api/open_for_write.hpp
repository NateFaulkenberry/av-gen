#pragma once

// The one way the engine puts a file on disk where a session, a project or a document names it (113's security
// read, 2026-12-01). An exclusive temporary file in the target's own folder -- mkstemp: O_CREAT|O_EXCL, so a link
// planted at the temporary name is never followed -- then a rename over the target, which REPLACES a link standing
// at the target instead of writing through it. Containment is PathPolicy::forWrite's job, before this is called;
// this makes the open itself unable to land anywhere else.

#include "core/error.hpp"

#include <filesystem>
#include <functional>
#include <string_view>

namespace avgen::api {

// `bytes` to `target`, whole or not at all. The new file is 0666 less the umask, as an ofstream would make it.
[[nodiscard]] Result<void> writeFileAtomic(const std::filesystem::path& target, std::string_view bytes);

// The contents of `from` (read as any read is; the caller has judged it) to `target`, as writeFileAtomic writes.
[[nodiscard]] Result<void> copyFileAtomic(const std::filesystem::path& from, const std::filesystem::path& target);

// For a writer that only takes a path (tinyexr): `write` is handed an exclusive temporary file this function just
// created in the target's folder (a regular file it owns, never a link) and fills it by path; then the rename.
[[nodiscard]] Result<void> publishViaTemp(const std::filesystem::path& target,
                                          const std::function<Result<void>(const std::filesystem::path&)>& write);

} // namespace avgen::api
