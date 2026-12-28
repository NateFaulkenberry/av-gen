#pragma once

// ADR-3360: what a rehearsal hears. A made-up pattern, or a sound file of the project's: never a capture device, and
// never a take's recording. It loops for as long as the playing lasts.

#include "core/error.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace avgen::app {

struct RehearsalSound {
    std::vector<float> samples; // interleaved
    std::uint32_t sampleRate = 48000;
    std::uint32_t channels = 2;
    std::string kind;        // "synthetic" | "file"
    std::string description; // for the report
    [[nodiscard]] std::uint64_t frames() const { return samples.size() / channels; }
};

// `spec`: null or "synthetic", or {"file": path}. A silent file is refused: judged against silence, a scene that
// answers sound would look as if only the keys moved it.
[[nodiscard]] Result<std::shared_ptr<const RehearsalSound>> rehearsalSound(const nlohmann::json& spec);

} // namespace avgen::app
