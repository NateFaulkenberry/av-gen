#pragma once

// ADR-2680..2683: what a document refusal teaches, and the key lookup behind it.
//
// `document.patch` refuses a key the engine does not read, and a block the scene loader rejects (ADR-2157). That
// refusal is right; on its own it left a model guessing (`castShadow`, `/environment/clouds`, `/volumetric`). The
// functions here turn a refusal into the next correct patch, deterministically and from the same sources that decide
// it:
//
//   - `unknownKeyAdvice`: for an unknown key, the near keys at that object (edit distance and shared stems), where
//     else in the schema the key is read, the object's valid keys (bounded), and a minimal example when one is known.
//   - `loaderAdvice`: for a scene-loader refusal ("clouds: a lobe needs 'c' ..."), the block it is about, its
//     required shape and a minimal valid example.
//   - `describeSchemaAt`: `document.schema`'s answer, the keys an object takes with types, ranges, defaults and an
//     example, generated from the document schema plus the guide table below.
//
// The guide table is the one authored part: a few blocks a scene author reaches for first (a light, clouds and their
// lobes, volumetric light, the environment), each with a summary, a minimal example and, where the engine can say,
// its defaults. tests/unit/test_patch_guidance.cpp loads every example through the engine, so an example the engine
// would refuse fails a test.

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::api {

// ---- schema walking (shared with document_tools.cpp) ---------------------------------------------------------------

// What a local `$ref` names in `root`, or null.
[[nodiscard]] const nlohmann::json* resolveSchemaRef(const nlohmann::json& root, const nlohmann::json& s);
// A sub-schema of `root` that validates on its own: its `$ref`s resolve against the root's `$defs`.
[[nodiscard]] nlohmann::json standaloneSchema(const nlohmann::json& sub, const nlohmann::json& root);
// The schema objects that apply to `value`: `s`, what its `$ref` names, and the `anyOf` form `value` matches (the
// first). False when a form should apply and none does.
bool schemaViews(const nlohmann::json& root, const nlohmann::json& s, const nlohmann::json& value,
                 std::vector<const nlohmann::json*>& views, int depth = 0);

// ---- the guide table ------------------------------------------------------------------------------------------------

struct BlockGuide {
    std::string pointer;               // a schema pointer, `*` for every element: "/lights/*", "/clouds"
    std::string summary;               // what the block is and its required shape, in a sentence or two
    nlohmann::json example;            // a minimal value the engine accepts at `pointer`
    std::vector<std::string> loaderPrefixes; // scene-loader messages about this block start with one of these
    nlohmann::json keys = nlohmann::json::object(); // for an untyped block: key -> description (the schema has none)
};

[[nodiscard]] const std::vector<BlockGuide>& blockGuides();
// The guide for a schema pointer ("/lights/*"), or null.
[[nodiscard]] const BlockGuide* guideFor(std::string_view schemaPointer);
// The defaults the engine fills in for a block it can say them for ("/lights/*", "/clouds",
// "/environment/volumetricLight"), or null.
[[nodiscard]] nlohmann::json blockDefaults(std::string_view schemaPointer);

// "/lights/0/castsShadow" -> "/lights/*/castsShadow" against the schema: an array index becomes `*`.
[[nodiscard]] std::string schemaPointerOf(const nlohmann::json& schemaRoot, std::string_view docPointer);

// ---- refusal advice -------------------------------------------------------------------------------------------------

struct KeyAdvice {
    std::string key;                     // the unknown key
    std::string parent;                  // the document pointer of the object it was written into
    std::vector<std::string> didYouMean; // near keys at that object, best first
    std::vector<std::string> elsewhere;  // schema pointers where the key (or a near one) is read, best first
    std::vector<std::string> validKeys;  // the object's keys, sorted, at most kMaxValidKeys
    bool validKeysTruncated = false;
    nlohmann::json example;              // {pointer, value} or null
    std::string message;                 // the sentence the finding carries
};
inline constexpr std::size_t kMaxValidKeys = 40;

// Advice for the unknown key at `pointer` in `doc` (the patched document), against `schemaRoot`.
[[nodiscard]] KeyAdvice unknownKeyAdvice(const nlohmann::json& schemaRoot, const nlohmann::json& doc,
                                         const std::string& pointer);

struct LoaderAdvice {
    std::string message;    // the loader's message, without the "scene file '': " prefix, plus the shape and example
    std::string pointer;    // the block's document pointer ("/clouds"), or empty
    std::string shape;      // the guide's summary
    nlohmann::json example; // {pointer, value} or null
};
// Advice for a scene-loader refusal message. `message` is the loader's; the result's is the one to show.
[[nodiscard]] LoaderAdvice loaderAdvice(std::string_view message);

// ---- document.schema ------------------------------------------------------------------------------------------------

// The keys the object (or array of objects) at `pointer` takes, with types, ranges, defaults and an example. On an
// unknown pointer, nothing, and `advice` says what was meant.
[[nodiscard]] std::optional<nlohmann::json> describeSchemaAt(const nlohmann::json& schemaRoot, std::string_view pointer,
                                                             bool withGuides, KeyAdvice* advice);

// What document.patch refuses in a patched scene, as findings: by the whole of both documents, or by the blocks that differ,
// which is what it does and must come to the same (ADR-3245).
[[nodiscard]] nlohmann::json newSceneFindingsJson(const nlohmann::json& before, const nlohmann::json& patched, bool whole);

// The candidates that look like `key` (the same but for case, a typo, a shared stem), best first.
[[nodiscard]] std::vector<std::string> nearKeys(const std::vector<std::string>& candidates, const std::string& key);

} // namespace avgen::api
