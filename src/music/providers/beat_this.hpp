#pragma once

// Beat This! (CPJKU, MIT code and weights): beats and bar lines from a trained model, as an optional provider.
//
// `analyseBeatThis` is one call for a CPU job: samples in, beat times, bar-line times, a beats-per-bar answer that may
// be "unknown", a confidence and the identity of the model that said so. The model is behind `FrameModel`, so the
// chunking, peak picking, bar snap and the meter and confidence rules are testable with no weights present. The Core ML
// implementation is in beat_this_coreml.hpp. Nothing here is a global, and nothing runs until a job calls it.

#include "music/providers/provider.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace avgen::music::providers::beat_this {

inline constexpr std::size_t kChunkFrames = 1500; // the model's training length, 30 s
inline constexpr std::size_t kBorderFrames = 6;   // frames each side of a chunk the model was not trained on

// Which model produced an answer. `checksum` is the model folder's own tree hash (see model_files.hpp), checked at load.
struct ModelIdentity {
    std::string variant;   // "final0" or "small0"
    std::string precision; // "32" or "16"
    std::string version;   // "beat_this 1.1.0 final0, Core ML float32"
    std::string checksum;  // sha256, 64 hex characters
};

// One chunk of the model: `spect` is kChunkFrames x 128 floats (row-major); each output is kChunkFrames logits.
class FrameModel {
public:
    virtual ~FrameModel() = default;
    [[nodiscard]] virtual Outcome<void> predict(std::span<const float> spect, std::span<float> beatLogits,
                                                std::span<float> downbeatLogits) = 0;
    [[nodiscard]] virtual const ModelIdentity& identity() const = 0;
};

struct BeatsPerBar {
    std::optional<int> value; // absent: the bars disagree, or there are too few to say
    std::string note;         // plain words for the log or an agent: why it is, or is not, known
};

struct BeatThisResult {
    std::vector<double> beats;     // seconds
    std::vector<double> downbeats; // seconds; each is also a beat time
    BeatsPerBar beatsPerBar;
    double confidence = 0.0;       // 0..1, see `confidenceOf`
    ModelIdentity model;
    double seconds = 0.0;          // wall time of the whole call
};

// `mono` is the mix averaged to one channel at `sampleRate`. Cancel and progress through `control`; a cancelled call
// returns `Unavailable{.cancelled = true}` and nothing else.
[[nodiscard]] Outcome<BeatThisResult> analyseBeatThis(FrameModel& model, std::span<const float> mono, double sampleRate,
                                                      const RunControl& control = {});

// ---- the steps, exposed for the tests --------------------------------------------------------------------------------

// Chunk start frames, as the reference's `split_piece` with avoid_short_end. A piece that fits in one chunk gives {-border}.
[[nodiscard]] std::vector<std::int64_t> chunkStarts(std::size_t frames);

// Fills `dst` (kChunkFrames x 128) with the chunk beginning at `start`: zero where it hangs over either end. For a piece
// shorter than one chunk the rest is the piece repeated, so the model sees music and not a long silence.
void fillChunk(std::span<const float> spect, std::size_t frames, std::int64_t start, std::span<float> dst);

// Joins per-chunk logits into one per-frame answer; earlier chunks win where they overlap (the reference's keep_first).
struct FrameLogits {
    std::vector<float> beat;
    std::vector<float> downbeat;
};
class ChunkJoiner {
public:
    explicit ChunkJoiner(std::size_t frames);
    void add(std::int64_t start, std::span<const float> beat, std::span<const float> downbeat);
    [[nodiscard]] FrameLogits finish() &&;

private:
    FrameLogits out_;
    std::vector<char> set_;
    std::size_t frames_;
};

struct Picks {
    std::vector<double> beats;
    std::vector<double> downbeats;
    std::vector<float> beatLogit; // the model's logit at each beat, for the confidence
};
// The reference's "minimal" post-processing: maxima within +-70 ms with logit > 0, adjacent frames averaged, each bar
// line moved to its nearest beat and duplicates removed.
[[nodiscard]] Picks pickPeaks(std::span<const float> beatLogits, std::span<const float> downbeatLogits);

// The usual number of beats between bar lines, or unknown. Known only when there are at least 4 bar lines and at least
// 80% of the bars hold the same count; a 5/4 or 7/8 piece the model cannot grid then says "unknown" and not 4.
[[nodiscard]] BeatsPerBar estimateBeatsPerBar(std::span<const double> beats, std::span<const double> downbeats);

// The model's own probability at the beats it picked, rescaled so a bare pick (50%) is 0 and a certain one is 1, and
// halved for each way the answer looks unreliable: no bar lines, or a bar count that disagrees. See the .cpp.
[[nodiscard]] double confidenceOf(const Picks& picks, const BeatsPerBar& meter);

} // namespace avgen::music::providers::beat_this
