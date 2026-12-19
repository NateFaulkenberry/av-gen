#include "core/hash.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <vector>

namespace avgen {

namespace {

constexpr std::array<std::uint32_t, 64> kRoundConstants = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

constexpr std::array<std::uint32_t, 8> kInitialState = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

constexpr std::uint32_t rotr(std::uint32_t x, int n) {
    return std::rotr(x, n);
}

std::uint32_t loadBigEndian(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

} // namespace

Sha256::Sha256() {
    reset();
}

void Sha256::reset() {
    state_ = kInitialState;
    buffered_ = 0;
    totalBytes_ = 0;
    buffer_.fill(0);
}

void Sha256::processBlock(const std::uint8_t* block) {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = loadBigEndian(block + i * 4);
    }
    for (std::size_t i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + s1 + ch + kRoundConstants[i] + w[i];
        const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256::update(std::span<const std::uint8_t> bytes) {
    totalBytes_ += bytes.size();
    std::size_t offset = 0;
    if (buffered_ > 0) {
        const std::size_t take = std::min(bytes.size(), buffer_.size() - buffered_);
        std::memcpy(buffer_.data() + buffered_, bytes.data(), take);
        buffered_ += take;
        offset = take;
        if (buffered_ < buffer_.size()) {
            return;
        }
        processBlock(buffer_.data());
        buffered_ = 0;
    }
    while (offset + 64 <= bytes.size()) {
        processBlock(bytes.data() + offset);
        offset += 64;
    }
    if (offset < bytes.size()) {
        buffered_ = bytes.size() - offset;
        std::memcpy(buffer_.data(), bytes.data() + offset, buffered_);
    }
}

void Sha256::update(std::string_view text) {
    update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

std::array<std::uint8_t, 32> Sha256::finish() {
    const std::uint64_t bitLength = totalBytes_ * 8;
    // Padding: 0x80, zeros to 56 mod 64, then the 64-bit big-endian bit length.
    const std::uint8_t one = 0x80;
    update(std::span<const std::uint8_t>(&one, 1));
    const std::uint8_t zero = 0;
    while (buffered_ != 56) {
        update(std::span<const std::uint8_t>(&zero, 1));
    }
    std::array<std::uint8_t, 8> length{};
    for (std::size_t i = 0; i < 8; ++i) {
        length[i] = static_cast<std::uint8_t>(bitLength >> (56 - 8 * i));
    }
    update(length);
    std::array<std::uint8_t, 32> digest{};
    for (std::size_t i = 0; i < 8; ++i) {
        digest[i * 4] = static_cast<std::uint8_t>(state_[i] >> 24);
        digest[i * 4 + 1] = static_cast<std::uint8_t>(state_[i] >> 16);
        digest[i * 4 + 2] = static_cast<std::uint8_t>(state_[i] >> 8);
        digest[i * 4 + 3] = static_cast<std::uint8_t>(state_[i]);
    }
    reset();
    return digest;
}

std::string Sha256::finishHex() {
    return hexString(finish());
}

std::string hexString(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0x0f]);
    }
    return out;
}

std::string sha256Hex(std::span<const std::uint8_t> bytes) {
    Sha256 h;
    h.update(bytes);
    return h.finishHex();
}

std::string sha256Hex(std::string_view text) {
    Sha256 h;
    h.update(text);
    return h.finishHex();
}

Result<std::string> sha256File(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return fail("cannot open '{}' for hashing", path.string());
    }
    constexpr std::size_t kChunk = 1u << 20; // 1 MB
    std::vector<std::uint8_t> chunk(kChunk);
    Sha256 h;
    while (in) {
        in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got > 0) {
            h.update(std::span<const std::uint8_t>(chunk.data(), got));
        }
    }
    if (in.bad()) {
        return fail("read error while hashing '{}'", path.string());
    }
    return h.finishHex();
}

namespace {
constexpr std::uint64_t kLaneA = 0x9E3779B97F4A7C15ull;
constexpr std::uint64_t kLaneB = 0xC2B2AE3D27D4EB4Full;
constexpr std::uint64_t kMixA = 0xBF58476D1CE4E5B9ull;
constexpr std::uint64_t kMixB = 0x94D049BB133111EBull;

std::uint64_t avalanche(std::uint64_t x) {
    x ^= x >> 30;
    x *= kMixA;
    x ^= x >> 27;
    x *= kMixB;
    x ^= x >> 31;
    return x;
}

// The running state of a Hash128, so a file can be hashed in chunks with the result of hashing it whole.
struct FastHasher {
    std::uint64_t a;
    std::uint64_t b;
    std::uint64_t length = 0;
    std::array<std::uint8_t, 8> tail{};
    std::size_t tailSize = 0;

    explicit FastHasher(std::uint64_t seed) : a(seed ^ kLaneA), b(std::rotl(seed, 32) ^ kLaneB) {}

    void word(std::uint64_t w) {
        a = std::rotl((a ^ w) * kMixA, 29) + b;
        b = std::rotl((b + w) * kMixB, 31) ^ a;
    }
    void update(std::span<const std::uint8_t> bytes) {
        length += bytes.size();
        std::size_t i = 0;
        if (tailSize > 0) {
            while (tailSize < 8 && i < bytes.size()) {
                tail[tailSize++] = bytes[i++];
            }
            if (tailSize < 8) {
                return;
            }
            std::uint64_t w = 0;
            std::memcpy(&w, tail.data(), 8);
            word(w);
            tailSize = 0;
        }
        for (; i + 8 <= bytes.size(); i += 8) {
            std::uint64_t w = 0;
            std::memcpy(&w, bytes.data() + i, 8);
            word(w);
        }
        for (; i < bytes.size(); ++i) {
            tail[tailSize++] = bytes[i];
        }
    }
    Hash128 finish() {
        std::uint64_t w = 0;
        std::memcpy(&w, tail.data(), tailSize);
        word(w ^ (static_cast<std::uint64_t>(tailSize) << 56));
        word(length);
        return Hash128{avalanche(a ^ std::rotl(b, 17)), avalanche(b + std::rotl(a, 41))};
    }
};
} // namespace

std::string Hash128::hex() const {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out(32, '0');
    for (int i = 0; i < 16; ++i) {
        out[static_cast<std::size_t>(15 - i)] = kDigits[(hi >> (4 * i)) & 0xF];
        out[static_cast<std::size_t>(31 - i)] = kDigits[(lo >> (4 * i)) & 0xF];
    }
    return out;
}

Hash128 fastHash128(std::span<const std::uint8_t> bytes, std::uint64_t seed) {
    FastHasher h(seed);
    h.update(bytes);
    return h.finish();
}

Result<Hash128> fastHash128File(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return fail("cannot open '{}' for hashing", path.string());
    }
    constexpr std::size_t kChunk = 1u << 20;
    std::vector<std::uint8_t> chunk(kChunk);
    FastHasher h(0);
    while (in) {
        in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got > 0) {
            h.update(std::span<const std::uint8_t>(chunk.data(), got));
        }
    }
    if (in.bad()) {
        return fail("read error while hashing '{}'", path.string());
    }
    return h.finish();
}

} // namespace avgen
