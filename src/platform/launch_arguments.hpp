#pragma once

namespace avgen::platform {

// ADR-3412: macOS takes a word on the command line that it does not know for a file to open, and hands it to the app as
// if Finder had. The command line is AV Gen's own to read. Before the first window; for this run only.
void keepArgumentsFromBeingOpened();

} // namespace avgen::platform
