#pragma once

// A user shader that draws a model's surface (ADR-3345). It is a shader layer of the stage "surface": the same file
// format, INPUTS and project entry, with a body that defines
//
//     fn surface(p: SurfacePoint, base: Surface) -> Surface
//
// instead of mainImage. `base` is the model's own material at that point, textures included; what the function returns
// is what the engine lights. Three pieces of WGSL come out of one body:
//
//   - the test module (`generateSurfaceTestModule`): the body alone, called on a sphere that fills the picture. The
//     check compiles and times it (rendering/shader_probe.hpp), so an author's mistake is reported against a short
//     module and not the engine's lit shader;
//   - the lit module (`spliceSurfaceIntoLitShader`): the entity shader with the function where a material program is
//     evaluated, so lights, shadows, fog, effects and the emission picture are the engine's own;
//   - the body's own module-scope names, renamed with a prefix in both, because the lit shader has hundreds of names
//     (`noise`, `hash`...) an author has no way to know. Lines are kept.

#include "core/error.hpp"
#include "shaders/shader_format.hpp"

#include <string>
#include <string_view>

namespace avgen::shaders {

inline constexpr std::string_view kSurfaceNamePrefix = "zu_";
inline constexpr std::size_t kMaxSurfaceShaders = 8; // switched on in one scene

// True when the body defines `fn surface(`.
[[nodiscard]] bool bodyDefinesSurface(const std::string& body);
// The names a surface body gets from the engine.
[[nodiscard]] bool isSurfaceName(std::string_view name);
// The body with every module-scope name it declares prefixed. Member names (after a dot, and struct fields) are kept.
[[nodiscard]] std::string prefixSurfaceNames(const std::string& body);

[[nodiscard]] std::string generateSurfaceTestModule(const ShaderDescription& description, const std::string& body);

// `litSource` is pbr.wgsl with its includes resolved. Fails when a piece of it this replaces is not there (a test holds
// the shader to that).
[[nodiscard]] Result<std::string> spliceSurfaceIntoLitShader(const std::string& litSource, const ShaderDescription& description,
                                                             const std::string& body);

} // namespace avgen::shaders
