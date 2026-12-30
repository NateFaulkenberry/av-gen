#pragma once

// ADR-3413: Export for sharing without the application: no window, no GPU, no sound.

#include "app/project_export.hpp"

#include <filesystem>

namespace avgen::app {

// `avgen --project <project> --export-project <Name.avgen> [--with-sources] [--with-videos] [--with-recordings]`: a copy of
// the project as it is on the disk. Never replaces anything. Exit codes: 0 written, 2 no project or no place for it, 3 it
// could not be made, 4 stopped.
int runExportProjectCommand(const std::filesystem::path& project, const std::filesystem::path& target,
                            const exporting::Boxes& boxes);

// `avgen --export-order <file>`: what Studio starts for itself (exporting::inProcessOf). Low priority; a line of JSON on
// stdout for each step and for the answer. It stops when its stdin ends, so it never outlives the Studio that asked.
int runExportOrderCommand(const std::filesystem::path& order);

} // namespace avgen::app
