// Procedural sky environment (ADR-036): the CPU reference of the analytic sky, the key-light
// resolution and the deterministic irradiance quadrature. `shaders/environment.wgsl`'s fs_sky is
// the transliteration; docs/lighting.md documents the model and its parameters.

#include "scene/sky.hpp"

#include <nlohmann/json.hpp>

#include "scene/scene_types.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace avgen::scene {

namespace {

// The aureole around the disc, as a fraction of the disc's radiance. Small: a plausible sky
// puts far more energy in the disc than in the halo, and coupling them any harder floods the
// whole environment when the sun is turned up. Mirrored by SKY_AUREOLE in environment.wgsl.
constexpr float kSunAureole = 0.02f;
constexpr float kGroundFade = 0.30f; // sin(elevation) below the horizon over which the sky eases to its ground colour, shaders/*.wgsl

float saturate1(float x) {
    return std::clamp(x, 0.0f, 1.0f);
}

float smoothstep1(float e0, float e1, float x) {
    if (e0 == e1) {
        return x < e0 ? 0.0f : 1.0f;
    }
    const float t = saturate1((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

glm::vec3 safeNormalize(const glm::vec3& v, const glm::vec3& fallback) {
    const float len2 = glm::dot(v, v);
    return len2 > 1e-12f ? v / std::sqrt(len2) : fallback;
}

class Hash64 {
public:
    void u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h_ = (h_ ^ ((v >> (8 * i)) & 0xFFu)) * 0x100000001b3ULL;
        }
    }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v == 0.0f ? 0.0f : v)); }
    void v3(const glm::vec3& v) {
        f32(v.x);
        f32(v.y);
        f32(v.z);
    }
    [[nodiscard]] std::uint64_t value() const { return h_; }

private:
    std::uint64_t h_ = 0xcbf29ce484222325ULL;
};

} // namespace

std::uint64_t SkyRuntime::hash() const {
    Hash64 h;
    h.v3(zenithColor);
    h.v3(horizonColor);
    h.v3(groundColor);
    h.f32(hazeWidth);
    h.v3(sunColor);
    h.f32(sunIntensity);
    h.f32(sunAngularRadius);
    h.f32(sunGlowWidth);
    h.f32(intensity);
    h.v3(sunDirection);
    // ADR-1864: an absent layer hashes as it always did
    if (cirrus.amount > 0.0f) {
        for (float v : {cirrus.amount, cirrus.coverage, cirrus.softness, cirrus.altitude, cirrus.length, cirrus.width,
                        cirrus.direction, cirrus.sunScatter, cirrus.seed, cirrus.reflection, cirrus.bands,
                        cirrus.bandWidth}) {
            h.f32(v);
        }
        h.v3(cirrus.litColor);
        h.v3(cirrus.shadeColor);
    }
    return h.value();
}

namespace {

constexpr float kSkyRelativeTolerance = 1.0f / 128.0f;
// A floor for a sky that is nearly black: a zenith at 1e-4 whose residual family weights move it by
// a few 1e-5 is invisible (1e-5 linear is a tenth of an 8-bit level at unit exposure).
constexpr float kSkyAbsoluteTolerance = 1e-5f;
// The chord between two unit vectors is their angle to first order; a cosine this close to 1 is not
// representable in float.
constexpr float kSkySunChordTolerance = 2.5e-4f; // 0.25 mrad

bool colourWithin(const glm::vec3& a, const glm::vec3& b) {
    const float scale = std::max({a.r, a.g, a.b, b.r, b.g, b.b});
    const glm::vec3 d = glm::abs(a - b);
    return std::max({d.r, d.g, d.b}) <= kSkyRelativeTolerance * scale + kSkyAbsoluteTolerance;
}

bool scalarWithin(float a, float b) {
    return std::abs(a - b) <= kSkyRelativeTolerance * std::max(std::abs(a), std::abs(b)) + kSkyAbsoluteTolerance;
}

} // namespace

bool skyWithinRebuildTolerance(const SkyRuntime& built, const SkyRuntime& current) {
    return colourWithin(built.zenithColor, current.zenithColor) &&
           colourWithin(built.horizonColor, current.horizonColor) &&
           colourWithin(built.groundColor, current.groundColor) &&
           colourWithin(built.sunColor, current.sunColor) && scalarWithin(built.hazeWidth, current.hazeWidth) &&
           scalarWithin(built.sunIntensity, current.sunIntensity) &&
           scalarWithin(built.sunAngularRadius, current.sunAngularRadius) &&
           scalarWithin(built.sunGlowWidth, current.sunGlowWidth) &&
           scalarWithin(built.intensity, current.intensity) &&
           glm::length(built.sunDirection - current.sunDirection) <= kSkySunChordTolerance &&
           packSkyCirrus(built.cirrus) == packSkyCirrus(current.cirrus) &&
           built.cirrus.reflection == current.cirrus.reflection; // ADR-1864: exact (a layer is authored, not swept)
}

const PunctualLight* skyKeyLight(const std::vector<PunctualLight>& lights) {
    const PunctualLight* firstDirectional = nullptr;
    for (const PunctualLight& light : lights) {
        if (!light.enabled || light.type != PunctualLight::Type::Directional) {
            continue;
        }
        if (light.role == PunctualLight::Role::Key) {
            return &light;
        }
        if (firstDirectional == nullptr) {
            firstDirectional = &light;
        }
    }
    return firstDirectional;
}

KeyLight frameKeyLight(const std::vector<PunctualLight>& lights) {
    KeyLight out;
    float best = 0.0f;
    bool bestCasts = false;
    for (const PunctualLight& light : lights) {
        if (!light.enabled || light.type != PunctualLight::Type::Directional || !(light.intensity > 0.0f)) {
            continue;
        }
        const glm::vec3 toLight = safeNormalize(-light.direction, glm::vec3(0.0f, 1.0f, 0.0f));
        if (toLight.y <= 0.0f) {
            continue; // below the horizon
        }
        const glm::vec3 radiance = light.color * colorTemperatureToRgb(light.temperature, light.tint) * light.intensity;
        const float power = 0.2126f * radiance.r + 0.7152f * radiance.g + 0.0722f * radiance.b;
        const bool casts = light.castsShadow;
        if ((casts && !bestCasts) || (casts == bestCasts && power > best)) {
            best = power;
            bestCasts = casts;
            out.toLight = toLight;
            out.radiance = radiance;
            out.valid = true;
        }
    }
    return out;
}

SkyRuntime resolveSky(const SkySettings& settings, const std::vector<PunctualLight>& lights) {
    SkyRuntime sky;
    sky.zenithColor = glm::max(settings.zenithColor, glm::vec3(0.0f));
    sky.horizonColor = glm::max(settings.horizonColor, glm::vec3(0.0f));
    sky.groundColor = glm::max(settings.groundColor, glm::vec3(0.0f));
    sky.hazeWidth = std::max(settings.hazeWidth, 1e-3f);
    sky.sunIntensity = std::max(settings.sunIntensity, 0.0f);
    sky.sunAngularRadius = std::clamp(settings.sunAngularRadius, 1e-3f, 1.5f);
    sky.sunGlowWidth = std::max(settings.sunGlowWidth, 1e-3f);
    sky.intensity = std::max(settings.intensity, 0.0f);
    sky.sunColor = glm::max(settings.sunColor, glm::vec3(0.0f));
    sky.sunDirection = safeNormalize(settings.sunDirection, glm::vec3(0.0f, 1.0f, 0.0f));
    sky.cirrus = settings.cirrus; // ADR-1864
    sky.cirrus.amount = std::clamp(settings.cirrus.amount, 0.0f, 1.0f);
    sky.cirrus.softness = std::max(settings.cirrus.softness, 1e-3f);
    sky.cirrus.altitude = std::max(settings.cirrus.altitude, 1.0f);
    sky.cirrus.length = std::max(settings.cirrus.length, 1.0f);
    sky.cirrus.width = std::max(settings.cirrus.width, 1.0f);
    sky.cirrus.litColor = glm::max(settings.cirrus.litColor, glm::vec3(0.0f));
    sky.cirrus.shadeColor = glm::max(settings.cirrus.shadeColor, glm::vec3(0.0f));
    sky.cirrus.sunScatter = std::max(settings.cirrus.sunScatter, 0.0f);
    sky.cirrus.reflection = std::clamp(settings.cirrus.reflection, 0.0f, 1.0f);
    sky.cirrus.bands = std::clamp(settings.cirrus.bands, 0.0f, 1.0f);
    sky.cirrus.bandWidth = std::max(settings.cirrus.bandWidth, 1.0f);

    const PunctualLight* key = settings.useKeyLight ? skyKeyLight(lights) : nullptr;
    if (key != nullptr) {
        // A light's `direction` is the direction the light travels, so the sun sits the other way.
        sky.sunDirection = safeNormalize(-key->direction, sky.sunDirection);
        // Tint by the key light's colour and temperature, normalised so the light's intensity
        // never doubles as sky brightness (that is `env/sky/sunIntensity`'s job).
        const glm::vec3 tint = key->color * colorTemperatureToRgb(key->temperature, key->tint);
        const float luminance = 0.2126f * tint.r + 0.7152f * tint.g + 0.0722f * tint.b;
        if (luminance > 1e-4f) {
            sky.sunColor = sky.sunColor * (tint / luminance);
        }
    }
    return sky;
}

glm::vec3 skyRadiance(const SkyRuntime& sky, const glm::vec3& dir, float minRadius) {
    const glm::vec3 d = safeNormalize(dir, glm::vec3(0.0f, 1.0f, 0.0f));
    const float h = saturate1(d.y);
    const float haze = std::exp(-h / std::max(sky.hazeWidth, 1e-3f));
    const glm::vec3 gradient = sky.zenithColor * (1.0f - haze) + sky.horizonColor * haze;
    const float band = smoothstep1(-0.03f, 0.03f, d.y);
    // The ground is reached over kGroundFade below the horizon, not in the sun band's few degrees, and never outshines
    // the horizon it fades from (ADR-3144). The same three lines are in the four shaders that draw this sky.
    const auto luma = [](const glm::vec3& c) { return 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b; };
    const glm::vec3 ground =
        sky.groundColor * std::min(1.0f, luma(sky.horizonColor) / std::max(luma(sky.groundColor), 1e-6f));
    const float groundBlend = smoothstep1(-kGroundFade, 0.0f, d.y);
    const glm::vec3 base = ground * (1.0f - groundBlend) + gradient * groundBlend;

    const float cosTheta = std::clamp(glm::dot(d, sky.sunDirection), -1.0f, 1.0f);
    const float theta = std::acos(cosTheta);
    const float radius = std::max(sky.sunAngularRadius, std::max(minRadius, 0.0f));
    const float energy = (sky.sunAngularRadius / radius) * (sky.sunAngularRadius / radius);
    const float disc = (1.0f - smoothstep1(radius * 0.85f, radius * 1.15f, theta)) * energy;
    const float glow = std::exp(-theta / std::max(sky.sunGlowWidth, 1e-3f)) * kSunAureole;
    const glm::vec3 sun = sky.sunColor * sky.sunIntensity * (disc + glow) * band;
    // ADR-1864: the streaks over the sky, and over (most of) the sun
    const CirrusSample cs = skyCirrus(sky.cirrus, d, sky.sunDirection);
    const glm::vec3 clouded = base * (1.0f - cs.cover) + cs.color * cs.cover;
    return (clouded + sun * (1.0f - 0.6f * cs.cover)) * sky.intensity;
}

// ---- ADR-1864: cirrus ------------------------------------------------------------------------------------------
// Everything below is shaders/sky_cirrus.wgsl, line for line: an integer hash (so the two agree bit for bit on the
// lattice), value noise, four octaves.

namespace {

float cirrusHash(std::int32_t x, std::int32_t y) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 0x8da6b343u ^ static_cast<std::uint32_t>(y) * 0xd8163841u;
    h = (h ^ (h >> 15)) * 0x2c1b3c6du;
    h = (h ^ (h >> 12)) * 0x297a2d39u;
    h ^= h >> 15;
    return static_cast<float>(h & 0x00ffffffu) / 16777216.0f;
}

float cirrusNoise(glm::vec2 p) {
    const glm::vec2 i = glm::floor(p);
    const glm::vec2 f = p - i;
    const glm::vec2 u = f * f * (3.0f - 2.0f * f);
    const auto xi = static_cast<std::int32_t>(i.x), yi = static_cast<std::int32_t>(i.y);
    const float a = cirrusHash(xi, yi), b = cirrusHash(xi + 1, yi);
    const float c = cirrusHash(xi, yi + 1), e = cirrusHash(xi + 1, yi + 1);
    return (a + (b - a) * u.x) + ((c + (e - c) * u.x) - (a + (b - a) * u.x)) * u.y;
}

float cirrusFbm(glm::vec2 p) {
    float sum = 0.0f, amp = 0.5f, norm = 0.0f;
    for (int o = 0; o < 4; ++o) {
        sum += amp * cirrusNoise(p);
        norm += amp;
        p = glm::vec2(p.x * 2.03f + 1.7f, p.y * 2.01f + 9.2f);
        amp *= 0.5f;
    }
    return sum / norm;
}

} // namespace

CirrusSample skyCirrus(const SkyCirrus& c, const glm::vec3& d, const glm::vec3& sunDirection) {
    CirrusSample out;
    if (!(c.amount > 0.0f) || d.y <= 0.0f) {
        return out;
    }
    const float y = std::max(d.y, 0.015f);
    const glm::vec2 plane = glm::vec2(d.x, d.z) * (c.altitude / y);
    const float a = glm::radians(c.direction);
    const glm::vec2 axis(std::cos(a), std::sin(a));
    const glm::vec2 q(glm::dot(plane, axis) / c.length, glm::dot(plane, glm::vec2(-axis.y, axis.x)) / c.width);
    // one warp across the streaks so they wander instead of ruling the sky
    const glm::vec2 seeded = q + glm::vec2(17.3f, 5.1f) * c.seed;
    const float warp = cirrusNoise(glm::vec2(seeded.x * 0.5f, seeded.y * 0.08f)) - 0.5f;
    const float n = cirrusFbm(glm::vec2(seeded.x, seeded.y + 3.0f * warp));
    const float horizon = smoothstep1(0.0f, 0.04f, d.y);
    out.cover = smoothstep1(c.coverage, c.coverage + c.softness, n) * c.amount * horizon;
    // ADR-1865: the bands -- a low-frequency field across (and slowly along) the streaks gathers them into a few broad
    // bands of uneven width and brightness, with clear sky between
    float brightness = 1.0f;
    if (c.bands > 0.0f) {
        const glm::vec2 bq(glm::dot(plane, axis) / (3.0f * c.length) + 3.7f * c.seed,
                           glm::dot(plane, glm::vec2(-axis.y, axis.x)) / c.bandWidth + 1.3f * c.seed);
        const float b = 0.65f * cirrusNoise(bq) + 0.35f * cirrusNoise(bq * 2.3f + glm::vec2(5.1f, 2.9f));
        out.cover *= 1.0f - c.bands * (1.0f - smoothstep1(0.42f, 0.62f, b));
        brightness = 1.0f + c.bands * (0.6f * b - 0.3f);
    }
    // lit toward the sun's side of the sky, shaded away from it, and brighter still near the sun
    const glm::vec2 flatD = glm::length(glm::vec2(d.x, d.z)) > 1e-5f ? glm::normalize(glm::vec2(d.x, d.z)) : glm::vec2(1, 0);
    const glm::vec2 flatS = glm::length(glm::vec2(sunDirection.x, sunDirection.z)) > 1e-5f
                                ? glm::normalize(glm::vec2(sunDirection.x, sunDirection.z))
                                : glm::vec2(1, 0);
    const float toward = 0.5f + 0.5f * glm::dot(flatD, flatS);
    const float forward = std::pow(std::max(glm::dot(d, sunDirection), 0.0f), 6.0f);
    out.color = (c.shadeColor + (c.litColor - c.shadeColor) * toward + c.litColor * (c.sunScatter * forward)) * brightness;
    return out;
}

std::array<glm::vec4, 5> packSkyCirrus(const SkyCirrus& c, float skyIntensity) {
    const float a = glm::radians(c.direction);
    return {glm::vec4(std::clamp(c.amount, 0.0f, 1.0f), c.coverage, std::max(c.softness, 1e-3f), std::max(c.altitude, 1.0f)),
            glm::vec4(glm::max(c.litColor, glm::vec3(0.0f)), std::max(c.length, 1.0f)),
            glm::vec4(glm::max(c.shadeColor, glm::vec3(0.0f)), std::max(c.width, 1.0f)),
            glm::vec4(std::cos(a), std::sin(a), std::max(c.sunScatter, 0.0f), c.seed),
            glm::vec4(std::clamp(c.bands, 0.0f, 1.0f), std::max(c.bandWidth, 1.0f), std::clamp(c.reflection, 0.0f, 1.0f),
                      std::max(skyIntensity, 0.0f))};
}

glm::vec3 environmentDominantDirection(const TextureData& equirect, float rotationRadians,
                                       float coreFraction) {
    constexpr glm::vec3 kFallback(0.0f, 1.0f, 0.0f);
    if (!equirect.isHdr() || equirect.width == 0 || equirect.height == 0) {
        return kFallback;
    }
    const std::size_t pixels = static_cast<std::size_t>(equirect.width) * equirect.height;
    if (equirect.data.size() < pixels * 16) {
        return kFallback;
    }
    const auto* rgba = reinterpret_cast<const float*>(equirect.data.data());
    const auto luminance = [rgba](std::size_t i) {
        return 0.2126f * rgba[i * 4 + 0] + 0.7152f * rgba[i * 4 + 1] + 0.0722f * rgba[i * 4 + 2];
    };

    float peak = 0.0f;
    for (std::size_t i = 0; i < pixels; ++i) {
        peak = std::max(peak, luminance(i));
    }
    if (!(peak > 0.0f)) {
        return kFallback;
    }
    // A sun or moon disc is orders of magnitude above its own halo, so any cut in this range picks
    // the disc alone; the centroid then averages away the sensor noise inside it.
    const float cut = peak * std::clamp(coreFraction, 1e-3f, 1.0f);

    constexpr float kPi = 3.14159265358979323846f;
    glm::vec3 acc(0.0f);
    double weightSum = 0.0;
    for (std::uint32_t y = 0; y < equirect.height; ++y) {
        const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(equirect.height);
        const float theta = v * kPi;
        const float sinTheta = std::sin(theta);
        const float cosTheta = std::cos(theta);
        for (std::uint32_t x = 0; x < equirect.width; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * equirect.width + x;
            const float lum = luminance(i);
            if (lum < cut) {
                continue;
            }
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(equirect.width);
            const float phi = (u - 0.5f) * 2.0f * kPi;
            // sin(theta) is the texel's solid angle: without it a feature near a pole would pull
            // the centroid by however many texels the projection stretched it into.
            const float w = lum * sinTheta;
            acc += glm::vec3(sinTheta * std::cos(phi), cosTheta, sinTheta * std::sin(phi)) * w;
            weightSum += static_cast<double>(w);
        }
    }
    if (weightSum <= 0.0) {
        return kFallback;
    }
    const glm::vec3 mapDir = safeNormalize(acc, kFallback);
    // `envRotate` takes world -> map, so the world direction of a map feature is the inverse.
    const float c = std::cos(rotationRadians);
    const float s = std::sin(rotationRadians);
    return glm::vec3(c * mapDir.x - s * mapDir.z, mapDir.y, s * mapDir.x + c * mapDir.z);
}

glm::vec3 skyIrradiance(const SkyRuntime& sky, const glm::vec3& n, int samples) {
    const int count = std::max(samples, 1);
    const glm::vec3 normal = safeNormalize(n, glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::vec3 up = std::abs(normal.y) > 0.999f ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
    const glm::vec3 tangent = glm::normalize(glm::cross(up, normal));
    const glm::vec3 bitangent = glm::cross(normal, tangent);
    // Fibonacci hemisphere with a cosine-distributed elevation: the estimator is the plain average.
    constexpr float kGolden = 2.39996322972865332f; // pi * (3 - sqrt(5))
    glm::vec3 acc(0.0f);
    for (int i = 0; i < count; ++i) {
        const float u = (static_cast<float>(i) + 0.5f) / static_cast<float>(count);
        const float phi = kGolden * static_cast<float>(i);
        const float cosTheta = std::sqrt(1.0f - u);
        const float sinTheta = std::sqrt(u);
        const glm::vec3 l = tangent * (sinTheta * std::cos(phi)) + bitangent * (sinTheta * std::sin(phi)) +
                            normal * cosTheta;
        acc += skyRadiance(sky, l);
    }
    return acc / static_cast<float>(count);
}

Result<SkyCirrus> skyCirrusFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("sky 'cirrus' must be an object");
    }
    SkyCirrus c;
    struct F {
        const char* key;
        float* target;
    };
    struct C {
        const char* key;
        glm::vec3* target;
    };
    const F floats[] = {{"amount", &c.amount},     {"coverage", &c.coverage},     {"softness", &c.softness},
                        {"altitude", &c.altitude}, {"length", &c.length},         {"width", &c.width},
                        {"direction", &c.direction}, {"sunScatter", &c.sunScatter}, {"seed", &c.seed},
                        {"reflection", &c.reflection}, {"bands", &c.bands}, {"bandWidth", &c.bandWidth}};
    const C colours[] = {{"litColor", &c.litColor}, {"shadeColor", &c.shadeColor}};
    for (auto it = j.begin(); it != j.end(); ++it) {
        bool known = false;
        for (const F& f : floats) {
            if (it.key() == f.key) {
                known = true;
                if (!it->is_number() || !std::isfinite(it->get<double>())) {
                    return fail("sky cirrus '{}' must be a finite number", f.key);
                }
                *f.target = it->get<float>();
            }
        }
        for (const C& col : colours) {
            if (it.key() == col.key) {
                known = true;
                if (!it->is_array() || it->size() != 3 || !(*it)[0].is_number() || !(*it)[1].is_number() ||
                    !(*it)[2].is_number()) {
                    return fail("sky cirrus '{}' must be three numbers", col.key);
                }
                *col.target = glm::vec3((*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>());
            }
        }
        if (!known) {
            return fail("sky cirrus has no key '{}'", it.key());
        }
    }
    if (c.amount < 0.0f || c.amount > 1.0f || c.reflection < 0.0f || c.reflection > 1.0f || c.bands < 0.0f ||
        c.bands > 1.0f) {
        return fail("sky cirrus 'amount', 'reflection' and 'bands' must be in [0, 1]");
    }
    return c;
}

nlohmann::json skyCirrusToJson(const SkyCirrus& c) {
    return {{"amount", c.amount},       {"coverage", c.coverage},
            {"softness", c.softness},   {"altitude", c.altitude},
            {"length", c.length},       {"width", c.width},
            {"direction", c.direction}, {"litColor", {c.litColor.r, c.litColor.g, c.litColor.b}},
            {"shadeColor", {c.shadeColor.r, c.shadeColor.g, c.shadeColor.b}},
            {"sunScatter", c.sunScatter}, {"seed", c.seed}, {"reflection", c.reflection},
            {"bands", c.bands}, {"bandWidth", c.bandWidth}};
}

} // namespace avgen::scene
