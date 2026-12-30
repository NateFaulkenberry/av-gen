#pragma once
// The one number a person sets. Nothing else goes in this file: the third number counts the commits since it was last
// changed (cmake/GitRevision.cmake, ADR-3415), so any other edit here would start the count again.
namespace avgen::api {
inline constexpr const char* kEngineMajorMinor = "0.3";
} // namespace avgen::api
