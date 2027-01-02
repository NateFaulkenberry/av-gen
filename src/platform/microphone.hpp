#pragma once

// ADR-3444: whether macOS lets the app hear audio inputs. Asking this never brings up the system's question.

namespace avgen::platform {

// True only where the answer is already no (refused, or not allowed by this Mac's rules). Not yet asked is not a no.
[[nodiscard]] bool microphoneRefused();

} // namespace avgen::platform
