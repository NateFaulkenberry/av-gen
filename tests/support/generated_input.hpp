#pragma once

// ADR-2234: inputs a test needs that are never committed -- Neon Dreams (a private project, and its commercial cast),
// Rainbow World, Musical Geography, the Rift, Aurora Borealis, and the synthetic audio of assets/audio/manifest.json.
//
// A test that needs one is tagged `[generated]` (and `[neon]` for Neon Dreams, which can never run in public CI: its
// cast is commercial) and skips with the path and the recipe when it is absent, rather than failing in a way that looks
// like a code defect -- or, worse, passing over nothing. A skip is not a pass: a `[generated]` run that skipped every
// case did not run them, and `tools/labs/run.py suite` reports the skip count with the verdict.
//
// In a worktree, `tools/link-generated-scenes.sh <worktree>` links the scenes the primary checkout has, and
// `tools/ci/generate-audio.sh` makes the manifest's audio.

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>

namespace avgen::testsupport {

#ifdef AVGEN_SOURCE_DIR
inline std::filesystem::path generatedInput(const std::string& repoRelative) {
    return std::filesystem::path(AVGEN_SOURCE_DIR) / repoRelative;
}
#endif

// Neon Dreams is a private project: `AVGEN_NEON_DREAMS_DIR` names its source folder (the one holding `scene/` and
// `meshes/`). Empty when unset.
inline std::filesystem::path neonDreamsDir() {
    const char* dir = std::getenv("AVGEN_NEON_DREAMS_DIR");
    return dir != nullptr ? std::filesystem::path(dir) : std::filesystem::path{};
}
inline std::filesystem::path neonDreamsProject() {
    return neonDreamsDir() / "scene" / "neon-dreams.json";
}

} // namespace avgen::testsupport

// Skips the current case, naming the absent input and how to make it. `recipe` is a sentence for a person.
#define AVGEN_REQUIRE_GENERATED(input_path, input_recipe)                                                                          \
    do {                                                                                                               \
        const std::filesystem::path avgen_generated_path_ = (input_path);                                                   \
        if (!std::filesystem::exists(avgen_generated_path_)) {                                                         \
            SKIP("[generated] " << avgen_generated_path_.string() << " is absent: it is a build output, never "        \
                                << "committed. " << (input_recipe) << " (in a worktree: tools/link-generated-scenes.sh)");   \
        }                                                                                                              \
    } while (false)

// Neon Dreams: never in the repository or in public CI. Tag the case `[neon][generated]`.
#define AVGEN_REQUIRE_NEON_DREAMS_DIR()                                                                                 \
    do {                                                                                                               \
        if (::avgen::testsupport::neonDreamsDir().empty()) {                                                           \
            SKIP("[neon] AVGEN_NEON_DREAMS_DIR is not set: Neon Dreams is a private project, not in the repository");    \
        }                                                                                                              \
    } while (false)
#define AVGEN_REQUIRE_NEON_DREAMS()                                                                                     \
    do {                                                                                                               \
        AVGEN_REQUIRE_NEON_DREAMS_DIR();                                                                               \
        AVGEN_REQUIRE_GENERATED(::avgen::testsupport::neonDreamsProject(),                                             \
                                "run build.py in that folder (needs the owner's cast in meshes/_thirdparty)");           \
    } while (false)
