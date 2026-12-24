#pragma once

// ADR-3071: the audio analysis an open repeats, kept on disk.
//
// Opening a project analyses its song (the analyzer, the offline beat grid, the meter, the causal onsets), the song's
// timbre when it has a `sonic` block, and every stem -- about 1.2 s of Neon Dreams' open after step 1 (ADR-3065..3070),
// all of it the same answer as the last time the same files were opened. Here each result is stored under a key made
// of everything it depends on:
//
//   - what was analysed: a 128-bit content hash (`fastHash128`) of the decoded song's samples, rate and channel count
//     (so an arrangement of clips keys on its mixdown), or of a stem file's bytes;
//   - how: every analysis parameter, written field by field (each config's size is asserted, so a new field breaks the
//     build here until it is keyed);
//   - by what: `kAnalysisCacheVersion`, the records' sizes, and the analyzers' fingerprint -- the hash of their output
//     on a fixed probe signal, computed once per process (`analyzerFingerprint`), so a change to any analyzer's
//     arithmetic that shows in that output invalidates every entry without anyone remembering to bump a number.
//
// A hit is the bytes a fresh analysis produced, read back: the frames compare equal field for field (the round-trip
// tests). A file that is missing, truncated, from another format version, under another key or failing its payload
// checksum is a miss, and the analysis runs as it always did.
//
// Where: `~/Library/Caches/avgen/analysis` (macOS's per-user cache directory, ADR-1811's), never the project folder and
// never the project file. `AVGEN_ANALYSIS_CACHE=<dir>` moves it, `off` (or `0`) turns it off. Entries are written
// atomically (a temporary file renamed into place) and the folder is held under `AVGEN_ANALYSIS_CACHE_MB` (default
// 2048), the least recently used entries deleted first. Deleting the folder costs the next open its analysis time.

#include "analysis/analysis_track.hpp"
#include "analysis/stem_analysis.hpp"
#include "audio/audio_file.hpp"
#include "audio/stem_source.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace avgen::analysis {

// Bump when a cached record's meaning changes in a way the fingerprint cannot see (a field reinterpreted, not
// recomputed). The record sizes and the fingerprint are in every key as well.
inline constexpr std::uint32_t kAnalysisCacheVersion = 1;

// ---- bytes ----------------------------------------------------------------------------------------------------------

// Only types without padding are written as bytes. A padding byte holds whatever the memory held before, so a padded
// struct written whole makes a key, the fingerprint or a payload differ from one process to the next (a struct with a
// `bool` before a `float` was the first build's cross-process cache miss). A padded record is written field by field
// (`writeCausalOnsets`, `TrackRecord`, `StemRecord`, timbre's record); a struct of 4-byte fields opts in below with
// its size pinned to the sum of its fields.
template <typename T>
struct PaddingFree : std::bool_constant<std::is_arithmetic_v<T> || std::is_enum_v<T>> {};
template <typename T, std::size_t N>
struct PaddingFree<std::array<T, N>> : PaddingFree<T> {};
template <>
struct PaddingFree<BeatTrackerConfig> : std::true_type {};
template <>
struct PaddingFree<StemOnsetConfig> : std::true_type {};
static_assert(sizeof(BeatTrackerConfig) == 18 * sizeof(float), "BeatTrackerConfig changed: check it has no padding");
static_assert(sizeof(StemOnsetConfig) == 5 * 4, "StemOnsetConfig changed: check it has no padding");
template <typename T>
inline constexpr bool kPaddingFree = PaddingFree<T>::value;

class ByteWriter {
public:
    template <typename T>
    void pod(const T& value) {
        static_assert(std::is_trivially_copyable_v<T> && kPaddingFree<T>, "a padded type: write it field by field");
        const auto* p = reinterpret_cast<const char*>(&value);
        out_.append(p, sizeof(T));
    }
    template <typename T>
    void vec(const std::vector<T>& values) {
        static_assert(std::is_trivially_copyable_v<T> && kPaddingFree<T>, "a padded type: write it field by field");
        pod(static_cast<std::uint64_t>(values.size()));
        if (!values.empty()) {
            out_.append(reinterpret_cast<const char*>(values.data()), values.size() * sizeof(T));
        }
    }
    void str(std::string_view text) {
        pod(static_cast<std::uint64_t>(text.size()));
        out_.append(text.data(), text.size());
    }
    [[nodiscard]] const std::string& bytes() const { return out_; }
    [[nodiscard]] std::string take() { return std::move(out_); }
    [[nodiscard]] Hash128 hash() const {
        return fastHash128({reinterpret_cast<const std::uint8_t*>(out_.data()), out_.size()});
    }

private:
    std::string out_;
};

class ByteReader {
public:
    explicit ByteReader(std::string_view bytes) : bytes_(bytes) {}
    template <typename T>
    bool pod(T& value) {
        static_assert(std::is_trivially_copyable_v<T> && kPaddingFree<T>, "a padded type: read it field by field");
        if (!ok_ || bytes_.size() - pos_ < sizeof(T)) {
            ok_ = false;
            return false;
        }
        std::memcpy(&value, bytes_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }
    template <typename T>
    bool vec(std::vector<T>& values) {
        static_assert(std::is_trivially_copyable_v<T> && kPaddingFree<T>, "a padded type: read it field by field");
        std::uint64_t n = 0;
        if (!pod(n) || n > (bytes_.size() - pos_) / sizeof(T)) {
            ok_ = false;
            return false;
        }
        values.resize(static_cast<std::size_t>(n));
        if (n > 0) {
            std::memcpy(values.data(), bytes_.data() + pos_, static_cast<std::size_t>(n) * sizeof(T));
        }
        pos_ += static_cast<std::size_t>(n) * sizeof(T);
        return true;
    }
    bool str(std::string& text) {
        std::uint64_t n = 0;
        if (!pod(n) || n > bytes_.size() - pos_) {
            ok_ = false;
            return false;
        }
        text.assign(bytes_.data() + pos_, static_cast<std::size_t>(n));
        pos_ += static_cast<std::size_t>(n);
        return true;
    }
    // Every byte read, and nothing left over.
    [[nodiscard]] bool done() const { return ok_ && pos_ == bytes_.size(); }
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] std::size_t position() const { return pos_; }

private:
    std::string_view bytes_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

// The causal onsets, field by field (the struct has padding); timbre's record stores them too.
void writeCausalOnsets(ByteWriter& w, const CausalOnsets& c);
[[nodiscard]] bool readCausalOnsets(ByteReader& r, CausalOnsets& c);

// ---- the store ------------------------------------------------------------------------------------------------------

class AnalysisCache {
public:
    // An empty directory is a cache that is off: every read misses and nothing is written.
    explicit AnalysisCache(std::filesystem::path directory, std::uint64_t capBytes = 2048ull << 20);

    // The process's cache, from `AVGEN_ANALYSIS_CACHE` / `AVGEN_ANALYSIS_CACHE_MB` (read once).
    static AnalysisCache& shared();

    [[nodiscard]] bool enabled() const { return !directory_.empty(); }
    [[nodiscard]] const std::filesystem::path& directory() const { return directory_; }

    // The payload stored under (kind, key), or nothing. A hit marks the entry recently used.
    [[nodiscard]] std::optional<std::string> read(std::string_view kind, const Hash128& key);
    // Stores the payload (atomically), then trims the folder to its cap. Failures are logged once and ignored: a cache
    // that cannot be written is a cache that misses.
    void write(std::string_view kind, const Hash128& key, std::string_view payload);

    struct Stats {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t writes = 0;
        std::uint64_t rejected = 0; // present but unreadable: truncated, another version, a bad checksum
    };
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] std::filesystem::path entryPath(std::string_view kind, const Hash128& key) const;

private:
    void trim();

    std::filesystem::path directory_;
    std::uint64_t capBytes_;
    mutable std::mutex mutex_;
    Stats stats_;
    bool warnedWrite_ = false;
};

// ---- the analyzers' fingerprint and the keys ------------------------------------------------------------------------

// The hash of the mix analyzer's and the stem analyzer's output on a fixed four-second probe (clicks on a 120 bpm grid,
// notes, noise, a side channel), computed on first use. The timbre cache (sonic, above this layer) fingerprints its own
// analyzer on `probeTrack()`.
[[nodiscard]] Hash128 analyzerFingerprint();
[[nodiscard]] const AnalysisTrack& probeTrack();

// ADR-3204: the song's identity for a project that stores answers about it: a hash of the decoded samples, the rate and
// the channel count and nothing else (not the analyser's version or settings, which change between app versions).
[[nodiscard]] Hash128 songContentHash(const audio::AudioFile& file);

[[nodiscard]] Hash128 mixKey(const audio::AudioFile& file, const AnalyzerConfig& config,
                             const BeatTrackerConfig& beatConfig);
// Errors: the file cannot be read.
[[nodiscard]] Result<Hash128> stemKey(const std::filesystem::path& file, const StemAnalysisConfig& config);

// ---- records --------------------------------------------------------------------------------------------------------

[[nodiscard]] std::string serializeTrack(const AnalysisTrack& track);
[[nodiscard]] std::optional<AnalysisTrack> deserializeTrack(std::string_view bytes);
[[nodiscard]] std::string serializeStem(const StemTrack& track, const audio::StemFileFacts& facts);
[[nodiscard]] bool deserializeStem(std::string_view bytes, StemTrack& track, audio::StemFileFacts& facts);

// ---- the cached analyses --------------------------------------------------------------------------------------------

struct CachedTrack {
    AnalysisTrack track;
    Hash128 key; // zero when the cache is off
    bool hit = false;
};
// `AnalysisTrack::analyze`, or the stored result of it for this content, parameters and analyzer.
[[nodiscard]] CachedTrack analyzeTrackCached(const audio::AudioFile& file, AnalyzerConfig config,
                                             BeatTrackerConfig beatConfig, AnalysisCache& cache);
// `StemTrack::analyzeFile`, or its stored result (the track and the file's facts) for this file's bytes and parameters.
// `hit` says which.
[[nodiscard]] Result<StemTrack> analyzeStemFileCached(const std::filesystem::path& path, StemAnalysisConfig config,
                                                      audio::StemFileFacts& facts, AnalysisCache& cache,
                                                      bool* hit = nullptr);

// Appends every field of an analyzer configuration to a key.
void keyAnalyzerConfig(ByteWriter& key, const AnalyzerConfig& config);

} // namespace avgen::analysis
