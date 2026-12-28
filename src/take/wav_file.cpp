#include "take/wav_file.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/types.h>
#include <unistd.h>
#endif

namespace avgen::take {

namespace {

constexpr float kFullScale = 8388608.0f; // 2^23
constexpr std::int32_t kMaxSample = 8388607;

void put(std::vector<std::uint8_t>& out, const char* tag) {
    out.insert(out.end(), tag, tag + 4);
}

void put(std::vector<std::uint8_t>& out, std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
}

std::uint32_t get(const std::uint8_t* p, int bytes) {
    std::uint32_t v = 0;
    for (int i = 0; i < bytes; ++i) {
        v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
    }
    return v;
}

int seek(std::FILE* f, std::uint64_t offset) {
#if defined(__unix__) || defined(__APPLE__)
    return ::fseeko(f, static_cast<off_t>(offset), SEEK_SET);
#else
    return _fseeki64(f, static_cast<long long>(offset), SEEK_SET);
#endif
}

} // namespace

std::vector<std::uint8_t> wavHeader(std::uint32_t sampleRate, std::uint32_t channels, std::uint64_t dataBytes) {
    const std::uint64_t riffBytes = dataBytes + kWavDataOffset - 8;
    const bool large = riffBytes > 0xFFFFFFFFull;
    const std::uint32_t blockAlign = channels * 3;
    std::vector<std::uint8_t> out;
    out.reserve(kWavDataOffset);
    put(out, large ? "RF64" : "RIFF");
    put(out, large ? 0xFFFFFFFFull : riffBytes, 4);
    put(out, "WAVE");
    put(out, large ? "ds64" : "JUNK");
    put(out, 28, 4);
    put(out, large ? riffBytes : 0, 8);
    put(out, large ? dataBytes : 0, 8);
    put(out, large ? dataBytes / std::max(blockAlign, 1u) : 0, 8);
    put(out, 0, 4);
    put(out, "fmt ");
    put(out, 40, 4);
    put(out, 0xFFFE, 2); // WAVE_FORMAT_EXTENSIBLE
    put(out, channels, 2);
    put(out, sampleRate, 4);
    put(out, static_cast<std::uint64_t>(sampleRate) * blockAlign, 4);
    put(out, blockAlign, 2);
    put(out, 24, 2);
    put(out, 22, 2);
    put(out, 24, 2);
    put(out, 0, 4); // no speaker positions: these are input channels
    static constexpr std::uint8_t kPcmGuid[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                                  0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    out.insert(out.end(), kPcmGuid, kPcmGuid + 16);
    put(out, "data");
    put(out, large ? 0xFFFFFFFFull : dataBytes, 4);
    return out;
}

Result<void> WavWriter::open(const std::filesystem::path& path, std::uint32_t sampleRate, std::uint32_t channels) {
    if (sampleRate == 0 || channels == 0 || channels > 256) {
        return fail("the take's audio needs a sample rate and 1 to 256 channels");
    }
    file_.reset(std::fopen(path.string().c_str(), "wb"));
    if (!file_) {
        return fail("cannot create the take's audio file");
    }
    sampleRate_ = sampleRate;
    channels_ = channels;
    frames_ = 0;
    clipped_ = 0;
    const auto header = wavHeader(sampleRate_, channels_, 0);
    if (std::fwrite(header.data(), 1, header.size(), file_.get()) != header.size()) {
        file_.reset();
        return fail("cannot write the take's audio file");
    }
    return {};
}

bool WavWriter::append(std::span<const float> interleaved) {
    if (!file_) {
        return false;
    }
    const std::size_t frames = interleaved.size() / channels_;
    const std::size_t samples = frames * channels_;
    bytes_.resize(samples * 3);
    for (std::size_t i = 0; i < samples; ++i) {
        const float x = std::isnan(interleaved[i]) ? 0.0f : interleaved[i];
        const float scaled = std::clamp(x, -2.0f, 2.0f) * kFullScale;
        auto v = static_cast<std::int32_t>(std::lround(scaled));
        if (x > 1.0f || x < -1.0f) {
            ++clipped_;
        }
        v = std::clamp(v, -kMaxSample - 1, kMaxSample);
        const auto u = static_cast<std::uint32_t>(v);
        bytes_[3 * i] = static_cast<std::uint8_t>(u);
        bytes_[3 * i + 1] = static_cast<std::uint8_t>(u >> 8);
        bytes_[3 * i + 2] = static_cast<std::uint8_t>(u >> 16);
    }
    if (std::fwrite(bytes_.data(), 1, bytes_.size(), file_.get()) != bytes_.size()) {
        return false;
    }
    frames_ += frames;
    return true;
}

bool WavWriter::appendSilence(std::uint64_t frames) {
    constexpr std::uint64_t kChunk = 4096;
    const std::vector<float> zeros(kChunk * std::max(channels_, 1u), 0.0f);
    while (frames > 0) {
        const std::uint64_t n = std::min(frames, kChunk);
        if (!append(std::span<const float>(zeros.data(), static_cast<std::size_t>(n) * channels_))) {
            return false;
        }
        frames -= n;
    }
    return true;
}

bool WavWriter::flush() {
    if (!file_) {
        return false;
    }
    const auto header = wavHeader(sampleRate_, channels_, frames_ * channels_ * 3);
    bool ok = seek(file_.get(), 0) == 0 && std::fwrite(header.data(), 1, header.size(), file_.get()) == header.size();
    ok = seek(file_.get(), kWavDataOffset + frames_ * channels_ * 3) == 0 && ok;
    ok = std::fflush(file_.get()) == 0 && ok;
#if defined(__unix__) || defined(__APPLE__)
    ok = ::fsync(::fileno(file_.get())) == 0 && ok;
#endif
    return ok;
}

Result<void> WavReader::open(const std::filesystem::path& path) {
    file_.reset(std::fopen(path.string().c_str(), "rb"));
    if (!file_) {
        return fail("cannot open the take's audio");
    }
    std::uint8_t h[kWavDataOffset];
    if (std::fread(h, 1, sizeof h, file_.get()) != sizeof h ||
        (std::memcmp(h, "RIFF", 4) != 0 && std::memcmp(h, "RF64", 4) != 0) || std::memcmp(h + 8, "WAVE", 4) != 0 ||
        std::memcmp(h + 48, "fmt ", 4) != 0 || std::memcmp(h + 96, "data", 4) != 0 || get(h + 70, 2) != 24) {
        file_.reset();
        return fail("the take's audio is not a file this app recorded");
    }
    channels_ = get(h + 58, 2);
    sampleRate_ = get(h + 60, 4);
    if (channels_ == 0 || sampleRate_ == 0) {
        file_.reset();
        return fail("the take's audio is damaged");
    }
    std::error_code ec;
    const std::uint64_t size = std::filesystem::file_size(path, ec);
    frames_ = ec || size < kWavDataOffset ? 0 : (size - kWavDataOffset) / (std::uint64_t{channels_} * 3);
    return {};
}

std::size_t WavReader::read(std::uint64_t frame, std::span<float> out) {
    if (!file_ || frame >= frames_) {
        return 0;
    }
    const auto frames = static_cast<std::size_t>(std::min<std::uint64_t>(out.size() / channels_, frames_ - frame));
    const std::size_t samples = frames * channels_;
    bytes_.resize(samples * 3);
    if (seek(file_.get(), kWavDataOffset + frame * channels_ * 3) != 0 ||
        std::fread(bytes_.data(), 1, bytes_.size(), file_.get()) != bytes_.size()) {
        return 0;
    }
    for (std::size_t i = 0; i < samples; ++i) {
        std::uint32_t u = get(bytes_.data() + 3 * i, 3);
        if ((u & 0x800000u) != 0) {
            u |= 0xFF000000u;
        }
        out[i] = static_cast<float>(static_cast<std::int32_t>(u)) / kFullScale;
    }
    return frames;
}

Result<std::uint64_t> repairWav(const std::filesystem::path& path) {
    std::uint64_t frames = 0;
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;
    {
        WavReader reader;
        if (auto r = reader.open(path); !r) {
            return std::unexpected(r.error());
        }
        frames = reader.frames();
        rate = reader.sampleRate();
        channels = reader.channels();
    }
    const std::uint64_t dataBytes = frames * channels * 3;
    std::error_code ec;
    std::filesystem::resize_file(path, kWavDataOffset + dataBytes, ec);
    if (ec) {
        return fail("cannot repair the take's audio");
    }
    FilePtr f(std::fopen(path.string().c_str(), "r+b"));
    const auto header = wavHeader(rate, channels, dataBytes);
    if (!f || std::fwrite(header.data(), 1, header.size(), f.get()) != header.size() || std::fflush(f.get()) != 0) {
        return fail("cannot repair the take's audio");
    }
    return frames;
}

} // namespace avgen::take
