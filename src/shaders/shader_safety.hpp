#pragma once

// The static guard on a shader layer someone else wrote (ADR-3187): the checks that run on the CPU, before any GPU
// sees the code, and the line mapping that points a GPU compiler's message at the author's own source.
//
// Why a static guard: a fragment shader with an unbounded loop does not fail, it runs until the operating system's GPU
// watchdog kills the command buffer -- seconds in which the window server shares the stalled GPU -- and Dawn offers no
// timeout of its own. So every loop in an agent-written layer must have a bound this code can read:
//
//   - `loop` and `while` are refused outright;
//   - a `for` must be `for (var i = A; i < B; i++)` (or <=, >, >=, ++, --, += k, -= k, i = i + k) with A and B integer
//     literals or module-scope integer constants, a step that moves towards the bound, and a counter the body never
//     writes; its trip count must be at most `maxLoopTrips`;
//   - the work per pixel, counted as loop trips multiplied through nesting and through calls into functions that loop,
//     must be at most `maxWorkPerPixel` per pass;
//   - private arrays are capped (`maxArrayElements`), and the body may not declare bindings of its own.
// And on the header: at most `maxPasses` passes, no pass target larger than the frame, at most `maxFloatTargets`
// float targets, at most `maxInputs` inputs, at most `maxSourceBytes` of source.
//
// What it does not do: prove a bounded shader is cheap. A 256-trip loop of texture reads is bounded and slow; the GPU
// probe (rendering/shader_probe.hpp) measures that, at a tiny size first, and refuses a layer over its budget.

#include "shaders/shader_format.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::shaders {

struct SafetyLimits {
    std::size_t maxSourceBytes = 64 * 1024;
    std::size_t maxInputs = 32;
    std::size_t maxPasses = 4;          // the output pass included
    std::size_t maxFloatTargets = 2;
    std::uint32_t maxTargetSide = 4096; // a literal pass size, in pixels
    std::uint64_t maxLoopTrips = 256;   // one loop
    std::uint64_t maxWorkPerPixel = 4096;
    std::uint64_t maxArrayElements = 1024;
};

// One finding, at a line of the author's source (1-based; 0 when it has no line: the whole file, or generated code).
struct ShaderDiagnostic {
    std::string severity = "error"; // error or warning
    std::size_t line = 0;
    std::size_t column = 0;
    std::string message;
    std::string where = "body"; // header, body, limits or generated
    [[nodiscard]] nlohmann::json toJson() const;
};

struct SafetyReport {
    bool ok = false;
    std::optional<ParsedShader> parsed; // set when the header parsed
    std::vector<ShaderDiagnostic> diagnostics;
    std::uint64_t workPerPixel = 0; // the costliest pass's loop work, as counted above
    std::size_t loops = 0;
    [[nodiscard]] nlohmann::json toJson() const;
    // The first error, as one line ("line 12: ..."), for a summary.
    [[nodiscard]] std::string firstError() const;
};

// Parses and checks `source` as a shader layer named `name`. Never throws; every problem is a diagnostic.
[[nodiscard]] SafetyReport checkShaderSafety(const std::string& source, const std::string& name,
                                             const SafetyLimits& limits = {});

// The prologue length `generateModuleSource` wrote on the module's first line; 0 when the line is not there.
[[nodiscard]] std::size_t prologueLineCount(const std::string& moduleSource);

// Maps a compiler line of the generated module to a line of the author's source: line L of the module is body line
// L - N (N prologue lines) and source line bodyLineOffset + (L - N) - 1. Empty for a line in generated code (the
// prologue, or the entry points after the body).
[[nodiscard]] std::optional<std::size_t> sourceLineForModuleLine(std::size_t moduleLine, std::size_t prologueLines,
                                                                 const ParsedShader& parsed);

// Reads a compiler's messages ("<label>:<line>:<col>: error: <text>", one per line, as gpu::ShaderLibrary::compile
// reports them) into diagnostics on the author's lines. A message it cannot place is kept with line 0, `generated`.
[[nodiscard]] std::vector<ShaderDiagnostic> mapCompilerMessages(const std::string& compilerText,
                                                                const std::string& moduleSource,
                                                                const ParsedShader& parsed);

} // namespace avgen::shaders
