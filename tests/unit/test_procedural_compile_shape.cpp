// ADR-1561: the procedural vertex stage calls the field evaluator from few places.
//
// The Metal compiler inlines a whole copy of a function at every call site. fields.wgsl's evaluator (every field
// kind) is large, and procedural.wgsl used to call it from each deformer branch of each of the four chain
// evaluations a lit vertex makes, plus the point path and the fiber pulls -- about twenty copies. A cold compile of
// the lit procedural pipeline took 126 s on an M2 Max, and the depth pipeline 88 s; the owner's first launch after
// a shader change sat on a blank window for minutes. After the restructure they compile in 23 s and 19 s.
//
// A compile-time budget cannot be tested without a GPU and minutes of wall time, so this guards the shape that
// makes it cheap: the number of call sites of the large functions, counted in the source text. A new call site of
// one of them is not wrong, but it costs a copy of the evaluator in every procedural pipeline -- route it through the
// existing one (fieldDeformerSample, deformRun, fiberPull) or raise the number here knowing what it costs.

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace {

#if defined(AVGEN_SHADER_SOURCE_DIR)
std::filesystem::path shaderDir() { return std::filesystem::path(AVGEN_SHADER_SOURCE_DIR); }
#else
std::filesystem::path shaderDir() { return std::filesystem::path(AVGEN_SOURCE_DIR) / "shaders"; }
#endif

std::string readStripped(const std::filesystem::path& path) {
    std::ifstream in(path);
    REQUIRE(in.good());
    std::stringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text.compare(i, 2, "//") == 0) {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
        }
        if (i < text.size()) {
            out += text[i];
        }
    }
    return out;
}

// Calls of `name(` that are not its declaration (`fn name(`).
int callSites(const std::string& text, const std::string& name) {
    const std::regex call("(^|[^A-Za-z0-9_])" + name + "\\(");
    int n = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), call); it != std::sregex_iterator(); ++it) {
        const std::size_t name0 = static_cast<std::size_t>(it->position(0) + it->length(1));
        if (name0 >= 3 && text.compare(name0 - 3, 3, "fn ") == 0) {
            continue;
        }
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("the procedural shader calls the field evaluator and the deformer chain from few places",
          "[adr1561][shaders]") {
    const std::string proc = readStripped(shaderDir() / "procedural.wgsl");
    // One vector and one scalar call in fieldDeformerSample, one vector call in fiberPull, and the fragment
    // stage's emissive field.
    CHECK(callSites(proc, "fieldVector") == 2);
    CHECK(callSites(proc, "fieldScalar") == 2);
    // The deformer chain: deformRun from procVertex's one loop (meshes, points and fibers) and from deformChain,
    // which only the wire stage calls.
    CHECK(callSites(proc, "deformRun") == 2);
    CHECK(callSites(proc, "deformChain") == 1);
    CHECK(callSites(proc, "deformWorld") == 0);
    CHECK(callSites(proc, "fiberPull") == 1);
    CHECK(callSites(proc, "fiberTurn") == 1);
    // The field deformers' arithmetic never samples on its own.
    CHECK(callSites(proc, "fieldDeformerSample") == 1);
}

TEST_CASE("the material interpreter runs a program's base and layers through one call", "[adr1561][shaders]") {
    // materialRunOps holds the op dispatch over every kind; pbr.wgsl, procedural.wgsl and sdf_raymarch.wgsl all
    // include it, and two call sites (the base, the layer loop) compiled it twice into each.
    const std::string material = readStripped(shaderDir() / "material.wgsl");
    CHECK(callSites(material, "materialRunOps") == 1);
    CHECK(callSites(material, "materialEvalOp") == 1);
}

namespace {

std::string readRaw(const std::filesystem::path& path) {
    std::ifstream in(path);
    REQUIRE(in.good());
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::size_t occurrences(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

} // namespace

// ADR-2510: the Draft city's batch module is procedural.wgsl with two lines replaced (procedural_renderer.cpp
// `batchModuleSource`): common.wgsl's object uniform, made a private copy the batch entries fill per record, and the
// unlit entry's signature, made a function the batch's unlit entry calls. A marker edited away turns the batch off at
// run time (a warning, and Draft's city drawn unbatched) rather than failing anything, so the markers are held here.
TEST_CASE("the Draft city batch's markers are in the shaders exactly once", "[adr2510][shaders]") {
    const std::string common = readRaw(shaderDir() / "common.wgsl");
    CHECK(occurrences(common, "@group(1) @binding(0) var<uniform> object: ObjectUniforms;") == 1);
    const std::string proc = readRaw(shaderDir() / "procedural.wgsl");
    CHECK(occurrences(proc, "@fragment\nfn fs_proc_unlit(in: ProcVertexOut, @builtin(front_facing) frontFacing: bool)") ==
          1);
    const std::string batch = readRaw(shaderDir() / "procedural_batch.wgsl");
    for (const char* entry : {"fn vs_proc_batch(", "fn vs_proc_batch_depth(", "fn fs_proc_batch(",
                              "fn fs_proc_batch_unlit(", "procShadeUnlitBatch("}) {
        INFO(entry);
        CHECK(occurrences(batch, entry) >= 1);
    }
    // the batch's own bindings are free in the procedural module's group 1 (0 is the one it replaces)
    for (const char* binding : {"@group(1) @binding(9)", "@group(1) @binding(10)", "@group(1) @binding(11)"}) {
        INFO(binding);
        CHECK(occurrences(proc, binding) == 0);
        CHECK(occurrences(common, binding) == 0);
    }
}
