#pragma once

// Going back to the version before (ADR-3418). When an update is about to replace the app, the app that runs is kept in
// ~/.avgen-install, where the installer keeps the one it replaces. A version that twice does not come through its start offers the kept
// one. `avgen previous` in Terminal (install.sh) does the same for a version that cannot even ask.
//
// Only the app is changed. No project is opened, and none is touched.

#include "core/error.hpp"

#include <filesystem>
#include <string>

#include <nlohmann/json_fwd.hpp>

namespace avgen::app::updates {

inline constexpr int kFailedStarts = 2;
inline constexpr double kStartedAfter = 10.0; // seconds: from then on a start has worked

[[nodiscard]] std::filesystem::path keptFolder(); // ~/.avgen-install, or empty without a home

// A copy that takes no room on the same disk. The one kept before stays until the new one is whole.
Result<void> keepApp(const std::string& appFolder, const std::filesystem::path& kept);
[[nodiscard]] std::string versionOfApp(const std::filesystem::path& app); // of an app that does not run, or empty

// How many starts of `version` in a row have not come through; this one counts as such until startedWell.
int noteStart(const std::filesystem::path& kept, const std::string& version);
void startedWell(const std::filesystem::path& kept);

// The kept app and this one change places, and `version` is held back. The kept app has to be whole and signed.
Result<void> goBack(const std::string& appFolder, const std::filesystem::path& kept, const std::string& version);
[[nodiscard]] std::string heldBack(const std::filesystem::path& kept); // the version gone back from, or empty

// At the start, before anything else. True: the kept version was put back and is being opened; this one has to end.
[[nodiscard]] bool offerToGoBack(const std::filesystem::path& executable);

// The version that saved this project, when it is newer than `version`; else empty.
[[nodiscard]] std::string savedByNewer(const nlohmann::json& project, const std::string& version);

} // namespace avgen::app::updates
