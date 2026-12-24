#include "analysis/analysis_cache.hpp"

#include "core/log.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <numbers>
#include <system_error>
#include <thread>

namespace avgen::analysis {

// A field added to any of these changes its size and stops the build here: key it (or store it) below, then update the
// size. A new analysis parameter that is not in the key would let a stale analysis answer for a new setting.
static_assert(sizeof(AnalyzerConfig) == 80, "AnalyzerConfig changed: key the new field in keyAnalyzerConfig");
static_assert(sizeof(StemAnalysisConfig) == 112, "StemAnalysisConfig changed: key the new field in stemKey");
static_assert(sizeof(AnalysisFrame) == 344, "AnalysisFrame changed: store the new field in TrackRecord");
static_assert(sizeof(StemFrame) == 384, "StemFrame changed: store the new field in StemRecord");
static_assert(sizeof(ResponseFeed) == 44, "ResponseFeed changed: store the new field in StemRecord");
static_assert(sizeof(CausalOnsets) == 64, "CausalOnsets changed: store the new field in writeCausalOnsets");
static_assert(sizeof(MeterEstimate) == 36, "MeterEstimate changed: store the new field in TrackRecord");

namespace {

constexpr char kMagic[8] = {'A', 'V', 'G', 'A', 'N', 'A', 'L', '1'};
constexpr std::string_view kExtension = ".avganal";

std::filesystem::path defaultDirectory() {
    if (const char* env = std::getenv("AVGEN_ANALYSIS_CACHE"); env != nullptr && *env != '\0') {
        const std::string_view value(env);
        if (value == "off" || value == "0") {
            return {};
        }
        return std::filesystem::path(value);
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        return std::filesystem::path(home) / "Library" / "Caches" / "avgen" / "analysis";
    }
    return std::filesystem::temp_directory_path() / "avgen-analysis";
}

std::uint64_t defaultCap() {
    if (const char* env = std::getenv("AVGEN_ANALYSIS_CACHE_MB"); env != nullptr && *env != '\0') {
        char* end = nullptr;
        const unsigned long long mb = std::strtoull(env, &end, 10);
        if (end != env && mb > 0) {
            return static_cast<std::uint64_t>(mb) << 20;
        }
    }
    return 2048ull << 20;
}

Hash128 hashOf(std::string_view bytes) {
    return fastHash128({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}

} // namespace

// ---- the store ------------------------------------------------------------------------------------------------------

AnalysisCache::AnalysisCache(std::filesystem::path directory, std::uint64_t capBytes)
    : directory_(std::move(directory)), capBytes_(capBytes) {}

AnalysisCache& AnalysisCache::shared() {
    static AnalysisCache cache(defaultDirectory(), defaultCap());
    return cache;
}

std::filesystem::path AnalysisCache::entryPath(std::string_view kind, const Hash128& key) const {
    return directory_ / (key.hex() + "." + std::string(kind) + std::string(kExtension));
}

AnalysisCache::Stats AnalysisCache::stats() const {
    const std::lock_guard lock(mutex_);
    return stats_;
}

std::optional<std::string> AnalysisCache::read(std::string_view kind, const Hash128& key) {
    if (!enabled()) {
        return std::nullopt;
    }
    const std::filesystem::path path = entryPath(kind, key);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        const std::lock_guard lock(mutex_);
        ++stats_.misses;
        return std::nullopt;
    }
    const std::streamoff size = in.tellg();
    std::string bytes(size > 0 ? static_cast<std::size_t>(size) : 0, '\0');
    in.seekg(0);
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const bool complete = in.gcount() == static_cast<std::streamsize>(bytes.size());

    // The header: magic, format version, kind, key, payload length and checksum. Anything off is a miss.
    ByteReader r(bytes);
    char magic[8] = {};
    std::uint32_t version = 0;
    std::string storedKind;
    Hash128 storedKey;
    std::uint64_t length = 0;
    Hash128 checksum;
    bool valid = complete;
    for (char& c : magic) {
        valid = valid && r.pod(c);
    }
    valid = valid && std::memcmp(magic, kMagic, sizeof(kMagic)) == 0 && r.pod(version) &&
            version == kAnalysisCacheVersion && r.str(storedKind) && storedKind == kind && r.pod(storedKey.lo) &&
            r.pod(storedKey.hi) && storedKey == key && r.pod(length) && r.pod(checksum.lo) && r.pod(checksum.hi);
    valid = valid && length == bytes.size() - r.position();
    std::string payload;
    if (valid) {
        payload = bytes.substr(r.position());
        valid = hashOf(payload) == checksum;
    }
    const std::lock_guard lock(mutex_);
    if (!valid) {
        ++stats_.rejected;
        ++stats_.misses;
        return std::nullopt;
    }
    ++stats_.hits;
    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec); // recently used
    return payload;
}

void AnalysisCache::write(std::string_view kind, const Hash128& key, std::string_view payload) {
    if (!enabled()) {
        return;
    }
    ByteWriter header;
    for (const char c : kMagic) {
        header.pod(c);
    }
    header.pod(kAnalysisCacheVersion);
    header.str(kind);
    header.pod(key.lo);
    header.pod(key.hi);
    header.pod(static_cast<std::uint64_t>(payload.size()));
    const Hash128 checksum = hashOf(payload);
    header.pod(checksum.lo);
    header.pod(checksum.hi);

    std::error_code ec;
    std::filesystem::create_directories(directory_, ec);
    const std::filesystem::path path = entryPath(kind, key);
    // Unique per process and thread, so two writers of one entry never share a temporary; the rename is atomic.
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path temporary =
        path.string() + ".tmp-" + std::to_string(static_cast<long long>(stamp)) + "-" +
        std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    bool ok = false;
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(header.bytes().data(), static_cast<std::streamsize>(header.bytes().size()));
            out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            ok = static_cast<bool>(out);
        }
    }
    if (ok) {
        std::filesystem::rename(temporary, path, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(temporary, ec);
        const std::lock_guard lock(mutex_);
        if (!warnedWrite_) {
            warnedWrite_ = true;
            log::warn("analysis cache: cannot write to '{}'; analyses are not kept this session", directory_.string());
        }
        return;
    }
    {
        const std::lock_guard lock(mutex_);
        ++stats_.writes;
    }
    trim();
}

void AnalysisCache::trim() {
    struct Entry {
        std::filesystem::path path;
        std::filesystem::file_time_type used;
        std::uint64_t size = 0;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory_, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!name.ends_with(kExtension)) {
            continue;
        }
        std::error_code e2;
        const auto size = it->file_size(e2);
        const auto used = it->last_write_time(e2);
        if (!e2) {
            entries.push_back({it->path(), used, size});
            total += size;
        }
    }
    if (total <= capBytes_) {
        return;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.used < b.used; });
    for (const Entry& e : entries) {
        if (total <= capBytes_ - capBytes_ / 10) {
            break;
        }
        std::error_code e2;
        if (std::filesystem::remove(e.path, e2)) {
            total -= e.size;
        }
    }
}

// ---- keys -----------------------------------------------------------------------------------------------------------

void keyAnalyzerConfig(ByteWriter& key, const AnalyzerConfig& c) {
    key.pod(c.sampleRate);
    key.pod(c.windowSize);
    key.pod(c.hopSize);
    key.pod(static_cast<std::uint64_t>(c.bands.size()));
    for (const BandDefinition& b : c.bands) {
        key.str(b.name);
        key.pod(b.lowHz);
        key.pod(b.highHz);
    }
    key.pod(c.normalizationDecaySeconds);
    key.pod(c.normalizationFloor);
    key.pod(c.onsetMedianFrames);
    key.pod(c.onsetThresholdScale);
    key.pod(c.onsetThresholdDelta);
    key.pod(c.minOnsetIntervalSeconds);
    key.pod(c.levelSmoothingSeconds);
    key.pod(c.energySmoothingSeconds);
    key.pod(c.onsetRateSeconds);
}

namespace {

void keyHeader(ByteWriter& key, std::string_view kind) {
    key.str(kind);
    key.pod(kAnalysisCacheVersion);
    key.pod(static_cast<std::uint64_t>(sizeof(AnalysisFrame)));
    key.pod(static_cast<std::uint64_t>(sizeof(StemFrame)));
    const Hash128 fingerprint = analyzerFingerprint();
    key.pod(fingerprint.lo);
    key.pod(fingerprint.hi);
}

} // namespace

namespace {
Hash128 sampleHash(const audio::AudioFile& file) {
    const auto samples = file.interleaved();
    return fastHash128({reinterpret_cast<const std::uint8_t*>(samples.data()), samples.size() * sizeof(float)});
}
} // namespace

Hash128 songContentHash(const audio::AudioFile& file) {
    const Hash128 content = sampleHash(file);
    ByteWriter w;
    w.str("song-content");
    w.pod(content.lo);
    w.pod(content.hi);
    w.pod(file.sampleRate());
    w.pod(static_cast<std::uint64_t>(file.channels()));
    return w.hash();
}

Hash128 mixKey(const audio::AudioFile& file, const AnalyzerConfig& config, const BeatTrackerConfig& beatConfig) {
    ByteWriter key;
    keyHeader(key, "mix");
    const Hash128 content = sampleHash(file);
    key.pod(content.lo);
    key.pod(content.hi);
    key.pod(file.sampleRate());
    key.pod(static_cast<std::uint64_t>(file.channels()));
    AnalyzerConfig effective = config;
    effective.sampleRate = file.sampleRate(); // what `analyze` runs with
    keyAnalyzerConfig(key, effective);
    key.pod(beatConfig);
    return key.hash();
}

Result<Hash128> stemKey(const std::filesystem::path& file, const StemAnalysisConfig& config) {
    auto content = fastHash128File(file);
    if (!content) {
        return std::unexpected(content.error());
    }
    ByteWriter key;
    keyHeader(key, "stem");
    key.pod(content->lo);
    key.pod(content->hi);
    keyAnalyzerConfig(key, config.analyzer);
    key.pod(config.onset);
    key.pod(config.hits);
    key.pod(config.gainDb);
    return key.hash();
}

// ---- records --------------------------------------------------------------------------------------------------------

void writeCausalOnsets(ByteWriter& w, const CausalOnsets& c) {
    w.pod(c.valid);
    w.pod(c.ratio);
    w.pod(c.hit);
    w.pod(c.strength);
    w.pod(c.odf);
    w.pod(c.flux);
    w.pod(c.bassDb);
    w.pod(c.levelDb);
    w.pod(c.midDb);
    w.pod(c.highDb);
    w.pod(c.onsetRegister);
}

bool readCausalOnsets(ByteReader& r, CausalOnsets& c) {
    return r.pod(c.valid) && r.pod(c.ratio) && r.pod(c.hit) && r.pod(c.strength) && r.pod(c.odf) && r.pod(c.flux) &&
           r.pod(c.bassDb) && r.pod(c.levelDb) && r.pod(c.midDb) && r.pod(c.highDb) && r.pod(c.onsetRegister);
}

namespace {

void writeMeter(ByteWriter& w, const MeterEstimate& m) {
    w.pod(m.downbeat);
    w.pod(m.downbeatConfidence);
    w.pod(m.downbeatScores);
    w.pod(m.phraseBars);
    w.pod(m.phraseEvidence);
    w.pod(m.valid);
}

bool readMeter(ByteReader& r, MeterEstimate& m) {
    return r.pod(m.downbeat) && r.pod(m.downbeatConfidence) && r.pod(m.downbeatScores) && r.pod(m.phraseBars) &&
           r.pod(m.phraseEvidence) && r.pod(m.valid);
}

void writeStemFrame(ByteWriter& w, const StemFrame& f) {
    w.pod(f.timeSeconds);
    w.pod(f.rms);
    w.pod(f.peak);
    w.pod(f.level);
    w.pod(f.onsetStrength);
    w.pod(f.centroid);
    w.pod(f.width);
    w.pod(f.bands);
    w.pod(f.onset);
    w.pod(f.onsetRegister);
    w.pod(f.stereo);
    w.pod(f.beatOnsetStrength);
    w.pod(f.beatLowStrength);
    w.pod(f.beatOnset);
    w.pod(f.feed.valid);
    w.pod(f.feed.hit);
    w.pod(f.feed.strength);
    w.pod(f.feed.onsetRatio);
    w.pod(f.feed.levelDb);
    w.pod(f.feed.bassDb);
    w.pod(f.feed.midDb);
    w.pod(f.feed.highDb);
    w.pod(f.feed.onsetRegister);
    w.pod(f.spectrumRow);
}

bool readStemFrame(ByteReader& r, StemFrame& f) {
    return r.pod(f.timeSeconds) && r.pod(f.rms) && r.pod(f.peak) && r.pod(f.level) && r.pod(f.onsetStrength) &&
           r.pod(f.centroid) && r.pod(f.width) && r.pod(f.bands) && r.pod(f.onset) && r.pod(f.onsetRegister) &&
           r.pod(f.stereo) && r.pod(f.beatOnsetStrength) && r.pod(f.beatLowStrength) && r.pod(f.beatOnset) &&
           r.pod(f.feed.valid) && r.pod(f.feed.hit) && r.pod(f.feed.strength) && r.pod(f.feed.onsetRatio) &&
           r.pod(f.feed.levelDb) && r.pod(f.feed.bassDb) && r.pod(f.feed.midDb) && r.pod(f.feed.highDb) &&
           r.pod(f.feed.onsetRegister) && r.pod(f.spectrumRow);
}

} // namespace

// ---- track and stem records ------------------------------------------------------------------------------------------

struct TrackRecord {
    static void frame(ByteWriter& w, const AnalysisFrame& f) {
        w.pod(f.frameIndex);
        w.pod(f.timeSeconds);
        w.pod(f.rms);
        w.pod(f.peak);
        w.pod(f.bandCount);
        w.pod(f.bandsRaw);
        w.pod(f.bands);
        w.pod(f.centroidHz);
        w.pod(f.centroidNorm);
        w.pod(f.flux);
        w.pod(f.onsetStrength);
        w.pod(f.onset);
        w.pod(f.beatStrength);
        w.pod(f.beatLowStrength);
        w.pod(f.onsetRegister);
        w.pod(f.tempoBpm);
        w.pod(f.tempoConfidence);
        w.pod(f.beat);
        w.pod(f.beatPhase);
        w.pod(f.beatCount);
        w.vec(f.magnitude);
        w.vec(f.spectrum);
        w.pod(f.bandLevels);
        w.pod(f.highRatioDb);
        w.pod(f.relativeFlux);
        w.pod(f.width);
        w.pod(f.stereo);
        w.pod(f.onsetRate);
        w.pod(f.energy);
        writeCausalOnsets(w, f.causal);
        w.pod(f.onsetStamp);
        w.pod(f.beatStamp);
        w.pod(f.liveSerial);
    }
    static bool frame(ByteReader& r, AnalysisFrame& f) {
        return r.pod(f.frameIndex) && r.pod(f.timeSeconds) && r.pod(f.rms) && r.pod(f.peak) && r.pod(f.bandCount) &&
               r.pod(f.bandsRaw) && r.pod(f.bands) && r.pod(f.centroidHz) && r.pod(f.centroidNorm) && r.pod(f.flux) &&
               r.pod(f.onsetStrength) && r.pod(f.onset) && r.pod(f.beatStrength) && r.pod(f.beatLowStrength) &&
               r.pod(f.onsetRegister) && r.pod(f.tempoBpm) && r.pod(f.tempoConfidence) && r.pod(f.beat) &&
               r.pod(f.beatPhase) && r.pod(f.beatCount) && r.vec(f.magnitude) && r.vec(f.spectrum) &&
               r.pod(f.bandLevels) && r.pod(f.highRatioDb) && r.pod(f.relativeFlux) && r.pod(f.width) &&
               r.pod(f.stereo) && r.pod(f.onsetRate) && r.pod(f.energy) && readCausalOnsets(r, f.causal) &&
               r.pod(f.onsetStamp) && r.pod(f.beatStamp) && r.pod(f.liveSerial);
    }
    static std::string write(const AnalysisTrack& t) {
        ByteWriter w;
        keyAnalyzerConfig(w, t.config_); // the config as analysed (read back below)
        w.pod(static_cast<std::uint64_t>(t.frames_.size()));
        for (const AnalysisFrame& f : t.frames_) {
            frame(w, f);
        }
        w.pod(t.beats_.tempoBpm);
        w.pod(t.beats_.confidence);
        w.vec(t.beats_.beatTimes);
        writeMeter(w, t.meter_);
        return w.take();
    }
    static std::optional<AnalysisTrack> read(std::string_view bytes) {
        ByteReader r(bytes);
        AnalysisTrack t;
        AnalyzerConfig& c = t.config_;
        std::uint64_t bandCount = 0;
        if (!(r.pod(c.sampleRate) && r.pod(c.windowSize) && r.pod(c.hopSize) && r.pod(bandCount)) ||
            bandCount > 64) {
            return std::nullopt;
        }
        c.bands.resize(static_cast<std::size_t>(bandCount));
        for (BandDefinition& b : c.bands) {
            if (!(r.str(b.name) && r.pod(b.lowHz) && r.pod(b.highHz))) {
                return std::nullopt;
            }
        }
        if (!(r.pod(c.normalizationDecaySeconds) && r.pod(c.normalizationFloor) && r.pod(c.onsetMedianFrames) &&
              r.pod(c.onsetThresholdScale) && r.pod(c.onsetThresholdDelta) && r.pod(c.minOnsetIntervalSeconds) &&
              r.pod(c.levelSmoothingSeconds) && r.pod(c.energySmoothingSeconds) && r.pod(c.onsetRateSeconds))) {
            return std::nullopt;
        }
        std::uint64_t frames = 0;
        if (!r.pod(frames) || frames > bytes.size() / 64) {
            return std::nullopt;
        }
        t.frames_.resize(static_cast<std::size_t>(frames));
        for (AnalysisFrame& f : t.frames_) {
            if (!frame(r, f)) {
                return std::nullopt;
            }
        }
        if (!(r.pod(t.beats_.tempoBpm) && r.pod(t.beats_.confidence) && r.vec(t.beats_.beatTimes) &&
              readMeter(r, t.meter_)) ||
            !r.done()) {
            return std::nullopt;
        }
        return t;
    }
};

struct StemRecord {
    static std::string write(const StemTrack& t, const audio::StemFileFacts& facts) {
        ByteWriter w;
        w.pod(static_cast<std::uint64_t>(t.frames_.size()));
        for (const StemFrame& f : t.frames_) {
            writeStemFrame(w, f);
        }
        w.pod(t.duration_);
        w.pod(t.hopSeconds_);
        w.pod(t.sampleRate_);
        w.pod(t.hits_);
        w.pod(facts.sampleRate);
        w.pod(facts.channels);
        w.pod(facts.frames);
        w.pod(facts.peak);
        w.pod(static_cast<std::uint64_t>(facts.nonFinite));
        w.pod(facts.silent);
        w.str(facts.format);
        w.vec(facts.probe);
        return w.take();
    }
    static bool read(std::string_view bytes, StemTrack& t, audio::StemFileFacts& facts) {
        ByteReader r(bytes);
        std::uint64_t nonFinite = 0;
        std::uint64_t frames = 0;
        if (!r.pod(frames) || frames > bytes.size() / 128) {
            return false;
        }
        t.frames_.resize(static_cast<std::size_t>(frames));
        for (StemFrame& f : t.frames_) {
            if (!readStemFrame(r, f)) {
                return false;
            }
        }
        const bool ok = r.pod(t.duration_) && r.pod(t.hopSeconds_) && r.pod(t.sampleRate_) &&
                        r.pod(t.hits_) && r.pod(facts.sampleRate) && r.pod(facts.channels) && r.pod(facts.frames) &&
                        r.pod(facts.peak) && r.pod(nonFinite) && r.pod(facts.silent) && r.str(facts.format) &&
                        r.vec(facts.probe) && r.done();
        facts.nonFinite = static_cast<std::size_t>(nonFinite);
        return ok;
    }
};

std::string serializeTrack(const AnalysisTrack& track) { return TrackRecord::write(track); }
std::optional<AnalysisTrack> deserializeTrack(std::string_view bytes) { return TrackRecord::read(bytes); }
std::string serializeStem(const StemTrack& track, const audio::StemFileFacts& facts) {
    return StemRecord::write(track, facts);
}
bool deserializeStem(std::string_view bytes, StemTrack& track, audio::StemFileFacts& facts) {
    StemTrack t;
    audio::StemFileFacts f;
    if (!StemRecord::read(bytes, t, f)) {
        return false;
    }
    track = std::move(t);
    facts = std::move(f);
    return true;
}

// ---- the fingerprint ------------------------------------------------------------------------------------------------

namespace {

// Four seconds, 48 kHz stereo: a decaying noise click on every beat of 120 bpm (louder on the downbeat), a bass note
// and a melody changing every half second, steady noise, and a right channel that differs from the left (width).
audio::AudioFile makeProbe() {
    constexpr std::uint32_t kRate = 48000;
    constexpr std::size_t kFrames = kRate * 4;
    std::vector<float> interleaved(kFrames * 2);
    std::uint64_t state = 0x2545F4914F6CDD1Dull;
    const auto noise = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return static_cast<float>(static_cast<double>(state >> 11) / static_cast<double>(1ull << 53)) * 2.0f - 1.0f;
    };
    constexpr float kNotes[] = {110.0f, 164.81f, 130.81f, 98.0f, 220.0f, 329.63f, 261.63f, 196.0f};
    for (std::size_t i = 0; i < kFrames; ++i) {
        const double t = static_cast<double>(i) / kRate;
        const std::size_t beat = static_cast<std::size_t>(t * 2.0);
        const double sinceBeat = t - static_cast<double>(beat) * 0.5;
        const float click = static_cast<float>(std::exp(-sinceBeat * 60.0)) * (beat % 4 == 0 ? 0.9f : 0.5f);
        const float note = kNotes[beat % 8];
        const auto tone = static_cast<float>(0.25 * std::sin(2.0 * std::numbers::pi * note * t) +
                                             0.12 * std::sin(2.0 * std::numbers::pi * note * 3.0 * t));
        const float n = noise();
        const float left = click * n + tone + 0.02f * n;
        const float right = click * n * 0.6f + tone * 0.8f + 0.03f * noise();
        interleaved[i * 2] = left;
        interleaved[i * 2 + 1] = right;
    }
    return audio::AudioFile::fromInterleaved(interleaved, 2, kRate);
}

struct Probe {
    AnalysisTrack track;
    Hash128 fingerprint;
};

const Probe& probe() {
    static const Probe p = [] {
        const audio::AudioFile file = makeProbe();
        Probe out;
        out.track = AnalysisTrack::analyze(file, AnalyzerConfig{}, BeatTrackerConfig{});
        StemAnalysisConfig stemConfig;
        stemConfig.hits = true;
        const StemTrack stem = StemTrack::analyze(file, stemConfig);
        ByteWriter w;
        w.str(TrackRecord::write(out.track));
        w.str(StemRecord::write(stem, audio::StemFileFacts{}));
        out.fingerprint = w.hash();
        return out;
    }();
    return p;
}

} // namespace

Hash128 analyzerFingerprint() { return probe().fingerprint; }
const AnalysisTrack& probeTrack() { return probe().track; }

// ---- the cached analyses --------------------------------------------------------------------------------------------

CachedTrack analyzeTrackCached(const audio::AudioFile& file, AnalyzerConfig config, BeatTrackerConfig beatConfig,
                               AnalysisCache& cache) {
    CachedTrack out;
    if (!cache.enabled()) {
        out.track = AnalysisTrack::analyze(file, std::move(config), beatConfig);
        return out;
    }
    out.key = mixKey(file, config, beatConfig);
    if (auto stored = cache.read("mix", out.key)) {
        if (auto track = deserializeTrack(*stored)) {
            out.track = std::move(*track);
            out.hit = true;
            return out;
        }
    }
    out.track = AnalysisTrack::analyze(file, std::move(config), beatConfig);
    cache.write("mix", out.key, serializeTrack(out.track));
    return out;
}

Result<StemTrack> analyzeStemFileCached(const std::filesystem::path& path, StemAnalysisConfig config,
                                        audio::StemFileFacts& facts, AnalysisCache& cache, bool* hit) {
    if (hit != nullptr) {
        *hit = false;
    }
    if (!cache.enabled()) {
        return StemTrack::analyzeFile(path, std::move(config), facts);
    }
    const auto key = stemKey(path, config);
    if (!key) {
        return StemTrack::analyzeFile(path, std::move(config), facts); // reports the unreadable file as it always did
    }
    if (auto stored = cache.read("stem", *key)) {
        StemTrack track;
        if (deserializeStem(*stored, track, facts)) {
            if (hit != nullptr) {
                *hit = true;
            }
            return track;
        }
    }
    auto track = StemTrack::analyzeFile(path, std::move(config), facts);
    if (track) {
        cache.write("stem", *key, serializeStem(*track, facts));
    }
    return track;
}

} // namespace avgen::analysis
