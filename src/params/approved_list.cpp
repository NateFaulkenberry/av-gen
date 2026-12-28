#include "params/approved_list.hpp"

namespace avgen::params {

const ApprovedThing* ApprovedList::find(std::string_view) const { return nullptr; }
Result<ApprovedThing> ApprovedList::approve(std::string, std::string, std::string, std::string) { return fail("not written yet"); }
bool ApprovedList::withdraw(std::string_view) { return false; }
nlohmann::json ApprovedList::toJson() const { return nullptr; }
ApprovedList ApprovedList::fromJsonLenient(const nlohmann::json&, std::vector<std::string>&) { return {}; }

} // namespace avgen::params
