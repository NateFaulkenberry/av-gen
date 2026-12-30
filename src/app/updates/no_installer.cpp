// Built instead of sparkle_installer.mm in every copy but the ready-built app.
#include "app/updates/updates.hpp"

namespace avgen::app::updates {
std::unique_ptr<Installer> makeInstaller(const std::string& /*appFolder*/) { return nullptr; }
std::string publicUpdateKey() { return {}; }
bool readyBuilt() { return false; }
} // namespace avgen::app::updates
