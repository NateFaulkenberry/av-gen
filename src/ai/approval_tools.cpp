#include "ai/approval_tools.hpp"

namespace avgen::ai {

void registerApprovalTools(ToolRegistry&) {}
nlohmann::json approvedContext(const app::Engine&) { return nullptr; }

} // namespace avgen::ai
