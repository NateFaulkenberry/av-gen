#include "assets/blend_links.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <set>
#include <string_view>

// tinyexr's zstd, which declares only its block calls in a header; the streaming calls are the standard ones, renamed.
extern "C" {
struct AvgenZstdIn {
    const void* src;
    size_t size;
    size_t pos;
};
struct AvgenZstdOut {
    void* dst;
    size_t size;
    size_t pos;
};
void* tinyexr_zstd_ZSTD_createDStream(void);
size_t tinyexr_zstd_ZSTD_freeDStream(void*);
size_t tinyexr_zstd_ZSTD_decompressStream(void*, AvgenZstdOut*, AvgenZstdIn*);
unsigned tinyexr_zstd_is_error(size_t);
}

namespace avgen::assets {

namespace {

constexpr std::array<std::string_view, 24> kEndings{
    ".blend", ".png", ".jpg", ".jpeg", ".webp", ".tif", ".tiff", ".exr", ".hdr", ".npz", ".npy", ".pkl",
    ".osl", ".glb", ".gltf", ".abc", ".vdb", ".usd", ".usdc", ".usdz", ".obj", ".fbx", ".mp4", ".json"};
constexpr std::size_t kLongest = 1024; // Blender's own path limit

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool wordChar(char c) { return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'z') || c == '_'; }
bool breaks(char c) {
    return static_cast<unsigned char>(c) < 0x20 || c == '"' || c == '\'' || c == '<' || c == '>' || c == '|' || c == 0x7f;
}

// Finds names in `text` whose dot is at or after `from`; returns where the next call must start (a name can run over the end).
std::size_t collect(std::string_view text, std::size_t from, bool last, std::set<std::string>& out) {
    std::size_t at = from;
    while ((at = text.find('.', at)) != std::string_view::npos) {
        if (!last && at + 8 > text.size()) {
            return at;
        }
        for (const std::string_view e : kEndings) {
            if (at + e.size() > text.size()) {
                continue;
            }
            bool same = true;
            for (std::size_t i = 0; same && i < e.size(); ++i) {
                same = lower(text[at + i]) == e[i];
            }
            if (!same || (at + e.size() < text.size() && wordChar(text[at + e.size()]))) {
                continue;
            }
            std::size_t begin = at;
            while (begin > 0 && at - begin < kLongest && !breaks(text[begin - 1])) {
                --begin;
            }
            const std::string_view name = text.substr(begin, at + e.size() - begin);
            if (name.size() > e.size()) {
                out.emplace(name);
                // A name inside a longer text (a script): its last word too.
                if (const std::size_t gap = name.find_last_of(" =,(["); gap != std::string_view::npos && gap + 1 < name.size() - e.size()) {
                    out.emplace(name.substr(gap + 1));
                }
            }
            break;
        }
        ++at;
    }
    return text.size();
}

// The names Blender gives its data: two letters for the kind, the name, a zero. Whole ones that end at or after `from`.
void collectThings(std::string_view text, std::size_t from, std::set<std::string>& out) {
    for (std::size_t end = text.find('\0', from); end != std::string_view::npos; end = text.find('\0', end + 1)) {
        std::size_t begin = end;
        while (begin > 0 && end - begin < 260 && static_cast<unsigned char>(text[begin - 1]) >= 0x20) {
            --begin;
        }
        const std::string_view t = text.substr(begin, end - begin);
        if (t.size() > 3 && (t.starts_with("OB") || t.starts_with("ME") || t.starts_with("GR"))) {
            out.insert(std::string(kBlendThing) + std::string(t.substr(2)));
        }
    }
}

struct Closer {
    void operator()(std::FILE* f) const { std::fclose(f); }
};
struct StreamFree {
    void operator()(void* s) const { tinyexr_zstd_ZSTD_freeDStream(s); }
};

} // namespace

Result<std::vector<std::string>> blendFileNames(const std::filesystem::path& file, const std::function<bool()>& stop) {
    const std::unique_ptr<std::FILE, Closer> in(std::fopen(file.c_str(), "rb"));
    if (!in) {
        return fail("cannot open '{}'", file.filename().string());
    }
    constexpr std::size_t kChunk = std::size_t{1} << 20;
    std::vector<char> raw(kChunk);
    std::string text; // the tail of what came before, then the new bytes
    std::size_t from = 0;
    std::set<std::string> names;
    const auto feed = [&](std::string_view bytes) {
        const std::size_t before = text.size();
        text.append(bytes);
        collectThings(text, before, names);
        const std::size_t next = collect(text, from, false, names);
        const std::size_t keepFrom = next > kLongest ? next - kLongest : 0;
        text.erase(0, keepFrom);
        from = next - keepFrom;
    };
    std::size_t n = std::fread(raw.data(), 1, raw.size(), in.get());
    const std::string_view head(raw.data(), n);
    if (head.starts_with("BLENDER")) {
        while (n > 0) {
            if (stop && stop()) {
                return fail("stopped");
            }
            feed({raw.data(), n});
            n = std::fread(raw.data(), 1, raw.size(), in.get());
        }
    } else if (head.starts_with("\x28\xb5\x2f\xfd")) {
        const std::unique_ptr<void, StreamFree> stream(tinyexr_zstd_ZSTD_createDStream());
        std::vector<char> plain(kChunk);
        bool first = true;
        std::size_t state = 1;
        while (n > 0) {
            if (stop && stop()) {
                return fail("stopped");
            }
            AvgenZstdIn src{raw.data(), n, 0};
            bool full = false;
            while (src.pos < src.size || full) {
                AvgenZstdOut dst{plain.data(), plain.size(), 0};
                state = tinyexr_zstd_ZSTD_decompressStream(stream.get(), &dst, &src);
                if (tinyexr_zstd_is_error(state) != 0) {
                    return fail("'{}' is damaged", file.filename().string());
                }
                if (first && dst.pos > 0) {
                    if (!std::string_view(plain.data(), dst.pos).starts_with("BLENDER")) {
                        return fail("'{}' is not a Blender file", file.filename().string());
                    }
                    first = false;
                }
                feed({plain.data(), dst.pos});
                full = dst.pos == dst.size && state != 0;
            }
            n = std::fread(raw.data(), 1, raw.size(), in.get());
        }
        if (state != 0 || first) {
            return fail("'{}' is cut short", file.filename().string());
        }
    } else {
        return fail("'{}' is not a Blender file", file.filename().string());
    }
    if (std::ferror(in.get()) != 0) {
        return fail("cannot read '{}'", file.filename().string());
    }
    collect(text, from, true, names);
    return std::vector<std::string>(names.begin(), names.end());
}

} // namespace avgen::assets
