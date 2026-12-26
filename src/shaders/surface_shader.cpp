#include "shaders/surface_shader.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <vector>

namespace avgen::shaders {

namespace {

constexpr auto kSurfaceNames = std::to_array<std::string_view>(
    {"Surface", "SurfacePoint", "surface", "surfaceBump", "surfaceBumpLocal", "Std", "Inputs", "sys", "inputs"});

bool nameStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_'; }
bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// One piece of the code outside comments.
struct Piece {
    std::size_t at = 0;
    std::string_view text; // a name, a number (swallowed whole, so 1e5f is no name), or one character
    bool name = false;
};

std::vector<Piece> pieces(std::string_view s) {
    std::vector<Piece> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            ++i;
        } else if (s.compare(i, 2, "//") == 0) {
            while (i < s.size() && s[i] != '\n') {
                ++i;
            }
        } else if (s.compare(i, 2, "/*") == 0) {
            int depth = 0;
            do {
                if (s.compare(i, 2, "/*") == 0) {
                    ++depth;
                    i += 2;
                } else if (s.compare(i, 2, "*/") == 0) {
                    --depth;
                    i += 2;
                } else {
                    ++i;
                }
            } while (depth > 0 && i < s.size());
        } else if (nameStart(c) || std::isdigit(static_cast<unsigned char>(c)) != 0) {
            const std::size_t from = i;
            while (i < s.size() && nameChar(s[i])) {
                ++i;
            }
            out.push_back({from, s.substr(from, i - from), nameStart(c)});
        } else {
            out.push_back({i, s.substr(i, 1), false});
            ++i;
        }
    }
    return out;
}

// What a surface body is given, in both modules. `surfaceNormalToWorld` is the module's own.
constexpr std::string_view kSurfaceTypes = R"(struct SurfacePoint {
    position: vec3<f32>,
    local: vec3<f32>,
    normal: vec3<f32>,
    view: vec3<f32>,
    uv: vec2<f32>,
    distance: f32,
    pixel: f32,
};
struct Surface {
    color: vec3<f32>,
    roughness: f32,
    emission: vec3<f32>,
    metallic: f32,
    normal: vec3<f32>,
    opacity: f32,
    occlusion: f32,
};
fn surfaceBump(normal: vec3<f32>, gradient: vec3<f32>) -> vec3<f32> {
    return normalize(normal - (gradient - normal * dot(gradient, normal)));
}
fn surfaceBumpLocal(normal: vec3<f32>, gradient: vec3<f32>) -> vec3<f32> {
    return surfaceBump(normal, surfaceNormalToWorld(gradient));
}
)";

constexpr std::string_view kTestSphere = R"(// ---- the test sphere ----
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let c = vec2<f32>(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0) * 0.98;
    let n = normalize(vec3<f32>(c, sqrt(max(1.0 - dot(c, c), 0.02))));
    var p: SurfacePoint;
    p.position = n;
    p.local = n;
    p.normal = n;
    p.view = vec3<f32>(0.0, 0.0, 1.0);
    p.uv = uv;
    p.distance = 3.0;
    p.pixel = 2.0 / max(sys.passSize.y, 1.0);
    var base: Surface;
    base.color = vec3<f32>(0.5);
    base.roughness = 0.5;
    base.normal = n;
    base.opacity = 1.0;
    base.occlusion = 1.0;
    let s = zu_surface(p, base);
    let light = max(dot(s.normal, vec3<f32>(0.4, 0.5, 0.77)), 0.0) * s.occlusion * s.opacity;
    return vec4<f32>(s.color * light + s.emission + vec3<f32>(s.roughness, s.metallic, 0.0) * 0.01, 1.0);
}
)";

// The body's caller in the lit shader. `base` starts as the material with its textures, which the lit shader then does
// not read again. A colour or a normal that is not a number would spread through bloom, so each is checked by its bits
// (a comparison with itself may be optimised away).
constexpr std::string_view kLitCaller = R"(
var<private> surfaceShadedNormal: vec3<f32>;
fn surfaceNumber(v: f32, instead: f32) -> f32 {
    return select(v, instead, (bitcast<u32>(v) & 0x7f800000u) == 0x7f800000u);
}
fn surfaceNumbers(v: vec3<f32>, instead: vec3<f32>) -> vec3<f32> {
    return vec3<f32>(surfaceNumber(v.x, instead.x), surfaceNumber(v.y, instead.y), surfaceNumber(v.z, instead.z));
}
fn surfaceEvaluate(ctx: MaterialContext, materialBase: MaterialResult, marchDraw: bool, parallax: Parallax,
                   tangentFrame: mat3x3<f32>, texMask: u32, tier: u32) -> MaterialResult {
    let styled = frame.lightCounts.z > 0.5;
    var base: Surface;
    base.color = materialBase.baseColor;
    base.roughness = materialBase.roughness;
    base.metallic = materialBase.metallic;
    base.emission = materialBase.emission;
    base.opacity = materialBase.opacity;
    base.normal = ctx.normal;
    base.occlusion = 1.0;
    if ((texMask & 1u) != 0u) {
        let texel = materialMap(baseColorTex, ctx.uv, marchDraw, parallax);
        if (!styled || object.flags.z > 0.5) {
            base.color = base.color * texel.rgb;
            base.opacity = base.opacity * texel.a;
        } else if (object.flags.x > 0.5) {
            base.opacity = base.opacity * texel.a;
        }
    }
    if ((texMask & 2u) != 0u) {
        let texel = materialMap(metallicRoughnessTex, ctx.uv, marchDraw, parallax);
        base.roughness = base.roughness * texel.g;
        base.metallic = base.metallic * texel.b;
    }
    if ((texMask & 4u) != 0u && tier < 2u && !styled) {
        let texel = materialMap(normalTex, ctx.uv, marchDraw, parallax).xyz * 2.0 - 1.0;
        base.normal = normalize(tangentFrame * normalize(vec3<f32>(texel.xy * object.material.z, texel.z)));
    }
    if ((texMask & 8u) != 0u) {
        base.emission = base.emission * materialMap(emissiveTex, ctx.uv, marchDraw, parallax).rgb;
    }
    if ((texMask & 16u) != 0u) {
        base.occlusion = 1.0 + object.material.w * (materialMap(occlusionTex, ctx.uv, marchDraw, parallax).r - 1.0);
    }
    var p: SurfacePoint;
    p.position = ctx.worldPosition;
    p.local = ctx.localPosition;
    p.normal = ctx.normal;
    p.view = ctx.viewDirection;
    p.uv = ctx.uv;
    p.distance = ctx.depth;
    p.pixel = ctx.footprint;
    let s = zu_surface(p, base);
    var result = materialBase;
    result.baseColor = clamp(surfaceNumbers(s.color, base.color), vec3<f32>(0.0), vec3<f32>(1.0));
    result.roughness = clamp(surfaceNumber(s.roughness, base.roughness), 0.0, 1.0);
    result.metallic = clamp(surfaceNumber(s.metallic, base.metallic), 0.0, 1.0);
    result.emission = clamp(surfaceNumbers(s.emission, base.emission), vec3<f32>(0.0), vec3<f32>(1000.0));
    // A cutout keeps the model's own shape, which the depth and the shadows were drawn with.
    let cutout = object.flags.x > 0.5 && object.flags.x < 1.5;
    result.opacity = select(clamp(surfaceNumber(s.opacity, base.opacity), 0.0, 1.0), base.opacity, cutout);
    result.occlusion = clamp(surfaceNumber(s.occlusion, base.occlusion), 0.0, 1.0);
    result.normal = vec3<f32>(0.0, 0.0, 1.0);
    let n = surfaceNumbers(s.normal, base.normal);
    surfaceShadedNormal = select(base.normal, normalize(n), dot(n, n) > 1e-8);
    return result;
}
fn surfaceNormalToWorld(v: vec3<f32>) -> vec3<f32> {
    return (object.normalMatrix * vec4<f32>(v, 0.0)).xyz;
}
)";

std::size_t lineCount(std::string_view s) { return static_cast<std::size_t>(std::count(s.begin(), s.end(), '\n')); }

std::string firstLine(const ShaderDescription& description, std::size_t lines) {
    return fmt::format("// avgen user shader '{}': {} prologue lines; body starts at line {}", description.name, lines, lines + 1);
}

} // namespace

bool isSurfaceName(std::string_view name) {
    return std::find(kSurfaceNames.begin(), kSurfaceNames.end(), name) != kSurfaceNames.end();
}

bool bodyDefinesSurface(const std::string& body) {
    const std::vector<Piece> p = pieces(body);
    for (std::size_t i = 0; i + 2 < p.size(); ++i) {
        if (p[i].text == "fn" && p[i + 1].text == "surface" && p[i + 2].text == "(") {
            return true;
        }
    }
    return false;
}

std::string prefixSurfaceNames(const std::string& body) {
    const std::vector<Piece> p = pieces(body);
    const auto text = [&](std::size_t i) { return i < p.size() ? p[i].text : std::string_view{}; };
    std::set<std::string_view> own;
    std::set<std::size_t> fields; // names in a struct's braces before a colon
    int depth = 0;
    bool inStruct = false;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const std::string_view t = p[i].text;
        if (t == "{" || t == "(") {
            ++depth;
        } else if (t == "}" || t == ")") {
            --depth;
            inStruct = inStruct && depth > 0;
        }
        if (inStruct && p[i].name && text(i + 1) == ":") {
            fields.insert(i);
        }
        if (depth != 0 || !p[i].name) {
            continue;
        }
        if (t == "fn" || t == "const" || t == "struct" || t == "alias" || t == "override") {
            own.insert(text(i + 1));
            inStruct = t == "struct";
        } else if (t == "var") {
            std::size_t j = i + 1;
            if (text(j) == "<") {
                while (j < p.size() && p[j].text != ">") {
                    ++j;
                }
                ++j;
            }
            own.insert(text(j));
        }
    }
    std::string out;
    out.reserve(body.size() + 256);
    std::size_t from = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        if (!p[i].name || !own.contains(p[i].text) || fields.contains(i) || (i > 0 && p[i - 1].text == ".")) {
            continue;
        }
        out.append(body, from, p[i].at - from);
        out.append(kSurfaceNamePrefix);
        from = p[i].at;
    }
    out.append(body, from);
    return out;
}

std::string generateSurfaceTestModule(const ShaderDescription& description, const std::string& body) {
    std::string prologue = "\n"; // line 1, written below
    prologue += standardUniformsWgsl(description, 0, 0);
    prologue += "@group(0) @binding(2) var linearSampler: sampler;\n"
                "@group(0) @binding(3) var inputImage: texture_2d<f32>;\n"
                "@group(0) @binding(4) var audioSpectrum: texture_2d<f32>;\n";
    prologue += kSurfaceTypes;
    prologue += "fn surfaceNormalToWorld(v: vec3<f32>) -> vec3<f32> { return v; }\n";
    prologue += "// ---- user body ----\n";
    std::string module = firstLine(description, lineCount(prologue)) + prologue + prefixSurfaceNames(body) + "\n";
    module += kTestSphere;
    module += fullScreenEntryPointsWgsl();
    return module;
}

Result<std::string> spliceSurfaceIntoLitShader(const std::string& litSource, const ShaderDescription& description,
                                               const std::string& body) {
    // Each piece of pbr_shade.wgsl that gives way, once each. The program slot is unused: the function is the program.
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kPieces = {{
        {"let programIndex = select(-1, materialSelect.program, LIT_PROGRAMS);", "let programIndex = 0;"},
        {"let programRuns = programIndex >= 0 &&\n"
         "                      materialProgramAdmits(programIndex, info.instanceRandom, distance(frame.cameraPos.xyz, worldPos));",
         "let programRuns = true;\n"},
        {"let program = evaluateMaterialProgramFast(programIndex, ctx, base); // ADR-1493",
         "let program = surfaceEvaluate(ctx, base, marchDraw, parallax, tangentFrame, texMask, tier);"},
        {"programNormal = program.normal;", "n = surfaceShadedNormal;"},
        {"let programFlags = materialProgramFlags(programIndex);", "let programFlags = MAT_FLAG_WRITES_EMISSION;"},
        // The maps are in `base` already.
        {"    if (hasBaseColor) {\n        if (frame.lightCounts.z < 0.5 || object.flags.z > 0.5) {",
         "    if (false) {\n        if (frame.lightCounts.z < 0.5 || object.flags.z > 0.5) {"},
        {"let hasMetalRough = (texMask & 2u) != 0u;", "let hasMetalRough = false;"},
        {"let hasEmissive = (texMask & 8u) != 0u;", "let hasEmissive = false;"},
        {"let hasOcclusion = (texMask & 16u) != 0u;", "let hasOcclusion = false;"},
    }};
    static constexpr std::pair<std::string_view, std::string_view> kNormalMap = {"if (hasNormal && tier < 2u) {", "if (false) {"};
    std::string module = litSource;
    const auto put = [&](std::string_view from, std::string_view to) -> Result<void> {
        const std::size_t at = module.find(from);
        if (at == std::string::npos || module.find(from, at + 1) != std::string::npos) {
            return fail("the lit shader does not have '{}' exactly once", from.substr(0, from.find('\n')));
        }
        module.replace(at, from.size(), to);
        return {};
    };
    for (const auto& [from, to] : kPieces) {
        if (auto r = put(from, to); !r) {
            return std::unexpected(r.error());
        }
    }
    if (auto r = put(kNormalMap.first, kNormalMap.second); !r) {
        return std::unexpected(r.error());
    }
    // Everything of the surface shader's goes after the engine's code; the first line says where the body is.
    std::string head = "\n" + module + "\n" + standardUniformsWgsl(description, 2, 13);
    head += kSurfaceTypes;
    head += kLitCaller;
    head += "// ---- user body ----\n";
    return firstLine(description, lineCount(head)) + head + prefixSurfaceNames(body) + "\n";
}

} // namespace avgen::shaders
