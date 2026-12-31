#include "core/build_info.hpp"

#include "avgen_build_info.hpp"

namespace avgen::build {

const char* version() { return AVGEN_VERSION; }
const char* revision() { return AVGEN_GIT_REVISION; }
const char* branch() { return AVGEN_GIT_BRANCH; }
const char* date() { return AVGEN_GIT_DATE; }
const char* type() { return AVGEN_BUILD_TYPE; }
bool dirty() { return AVGEN_GIT_DIRTY != 0; }

} // namespace avgen::build
