#include "assets/asset_probe.hpp"

#include <miniaudio.h>
#include <stb_image.h>
#include <tinyexr.h>

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <set>

namespace avgen::assets {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string lowerExt(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

std::string sniffImage(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    unsigned char m[8] = {};
    in.read(reinterpret_cast<char*>(m), sizeof m);
    if (m[0] == 0x76 && m[1] == 0x2f && m[2] == 0x31 && m[3] == 0x01) return "exr";
    if (m[0] == 0x89 && m[1] == 'P') return "png";
    if (m[0] == 0xFF && m[1] == 0xD8) return "jpeg";
    if (m[0] == '#' && m[1] == '?') return "hdr";
    if (m[0] == 'B' && m[1] == 'M') return "bmp";
    if (m[0] == '8' && m[1] == 'B' && m[2] == 'P' && m[3] == 'S') return "psd";
    return "tga";
}

const char* exrPixelType(int type) {
    switch (type) {
    case TINYEXR_PIXELTYPE_UINT: return "uint";
    case TINYEXR_PIXELTYPE_HALF: return "half";
    case TINYEXR_PIXELTYPE_FLOAT: return "float";
    default: return "unknown";
    }
}

Result<ImageHeader> readExrHeader(const fs::path& path) {
    EXRVersion version;
    if (ParseEXRVersionFromFile(&version, path.string().c_str()) != TINYEXR_SUCCESS) {
        return fail("'{}' is not an OpenEXR file", path.filename().string());
    }
    ImageHeader h;
    h.container = "exr";
    h.hdr = true;
    h.bitDepth = 32;
    h.exrTiled = version.tiled != 0;
    h.exrMultipart = version.multipart != 0;
    if (version.multipart != 0) {
        return h; // dimensions live per part; the engine reads RGBA from a single-part file only
    }
    EXRHeader header;
    InitEXRHeader(&header);
    const char* err = nullptr;
    const int ret = ParseEXRHeaderFromFile(&header, &version, path.string().c_str(), &err);
    if (ret != TINYEXR_SUCCESS) {
        std::string message = err != nullptr ? err : "unreadable EXR header";
        if (err != nullptr) {
            FreeEXRErrorMessage(err);
        }
        return fail("'{}': {}", path.filename().string(), message);
    }
    h.width = static_cast<std::uint32_t>(header.data_window.max_x - header.data_window.min_x + 1);
    h.height = static_cast<std::uint32_t>(header.data_window.max_y - header.data_window.min_y + 1);
    h.channels = header.num_channels;
    for (int i = 0; i < header.num_channels; ++i) {
        h.exrChannels.push_back({header.channels[i].name, exrPixelType(header.channels[i].pixel_type)});
    }
    FreeEXRHeader(&header);
    return h;
}

} // namespace

json ImageHeader::toJson() const {
    json j{{"width", width}, {"height", height}, {"channels", channels}, {"bitDepth", bitDepth},
           {"hdr", hdr},     {"container", container}};
    if (container == "exr") {
        json channelList = json::array();
        for (const ExrChannel& c : exrChannels) {
            channelList.push_back(json{{"name", c.name}, {"pixelType", c.pixelType}});
        }
        j["exr"] = json{{"channels", std::move(channelList)}, {"tiled", exrTiled}, {"multipart", exrMultipart}};
    }
    return j;
}

Result<ImageHeader> readImageHeader(const fs::path& path) {
    if (sniffImage(path) == "exr" || lowerExt(path) == ".exr") {
        return readExrHeader(path);
    }
    const std::string file = path.string();
    int w = 0;
    int h = 0;
    int n = 0;
    if (stbi_info(file.c_str(), &w, &h, &n) == 0) {
        const char* reason = stbi_failure_reason();
        return fail("'{}' is not an image this engine can decode ({})", path.filename().string(),
                    reason != nullptr ? reason : "unrecognised format");
    }
    ImageHeader out;
    out.width = static_cast<std::uint32_t>(w);
    out.height = static_cast<std::uint32_t>(h);
    out.channels = n;
    out.container = sniffImage(path);
    out.hdr = stbi_is_hdr(file.c_str()) != 0;
    out.bitDepth = out.hdr ? 32 : (stbi_is_16_bit(file.c_str()) != 0 ? 16 : 8);
    return out;
}

json AudioHeader::toJson() const {
    return json{{"sampleRate", sampleRate}, {"channels", channels}, {"nativeFormat", nativeFormat},
                {"declaredFrames", declaredFrames}, {"declaredSeconds", declaredSeconds}};
}

Result<AudioHeader> readAudioHeader(const fs::path& path) {
    ma_decoder_config config = ma_decoder_config_init(ma_format_unknown, 0, 0);
    ma_decoder decoder{};
    if (ma_decoder_init_file(path.string().c_str(), &config, &decoder) != MA_SUCCESS) {
        return fail("'{}' is not audio this engine can decode", path.filename().string());
    }
    ma_format format = ma_format_unknown;
    ma_uint32 channels = 0;
    ma_uint32 rate = 0;
    ma_decoder_get_data_format(&decoder, &format, &channels, &rate, nullptr, 0);
    ma_uint64 frames = 0;
    if (ma_decoder_get_length_in_pcm_frames(&decoder, &frames) != MA_SUCCESS) {
        frames = 0;
    }
    ma_decoder_uninit(&decoder);
    AudioHeader h;
    h.sampleRate = rate;
    h.channels = channels;
    switch (format) {
    case ma_format_u8: h.nativeFormat = "u8"; break;
    case ma_format_s16: h.nativeFormat = "s16"; break;
    case ma_format_s24: h.nativeFormat = "s24"; break;
    case ma_format_s32: h.nativeFormat = "s32"; break;
    case ma_format_f32: h.nativeFormat = "f32"; break;
    default: h.nativeFormat = "unknown"; break;
    }
    h.declaredFrames = frames;
    h.declaredSeconds = rate > 0 ? static_cast<double>(frames) / rate : 0.0;
    return h;
}

json ModelHeader::toJson() const {
    return json{{"container", container}, {"generator", generator}, {"version", version},
                {"extensionsUsed", extensionsUsed}, {"extensionsRequired", extensionsRequired}};
}

Result<json> readGltfDocument(const fs::path& path, std::string* container) {
    constexpr std::uint32_t kMaxJson = 256u * 1024u * 1024u;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return fail("cannot open '{}'", path.string());
    }
    unsigned char head[12] = {};
    in.read(reinterpret_cast<char*>(head), sizeof head);
    const auto u32 = [](const unsigned char* p) {
        return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
               (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
    };
    std::string text;
    if (in.gcount() == 12 && u32(head) == 0x46546C67u) { // "glTF"
        unsigned char chunk[8] = {};
        in.read(reinterpret_cast<char*>(chunk), sizeof chunk);
        const std::uint32_t length = u32(chunk);
        if (in.gcount() != 8 || u32(chunk + 4) != 0x4E4F534Au || length > kMaxJson) {
            return fail("'{}': the first GLB chunk is not a reasonable JSON chunk", path.filename().string());
        }
        text.resize(length);
        in.read(text.data(), static_cast<std::streamsize>(length));
        if (static_cast<std::uint32_t>(in.gcount()) != length) {
            return fail("'{}': the GLB is truncated", path.filename().string());
        }
        if (container != nullptr) *container = "glb";
    } else {
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (ec || size > kMaxJson) {
            return fail("'{}' is too large to be a .gltf document", path.filename().string());
        }
        in.clear();
        in.seekg(0);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (container != nullptr) *container = "gltf";
    }
    // JSON readers disagree about a key written twice (this one keeps the last, the loader's the first), so a document
    // could show one file here and load another. Refused where it would matter: what names a file.
    std::vector<std::set<std::string>> open;
    bool repeated = false;
    const json::parser_callback_t watch = [&](int, json::parse_event_t event, json& parsed) {
        if (event == json::parse_event_t::object_start) {
            open.emplace_back();
        } else if (event == json::parse_event_t::object_end && !open.empty()) {
            open.pop_back();
        } else if (event == json::parse_event_t::key && !open.empty()) {
            const auto& key = parsed.get_ref<const std::string&>();
            if ((key == "uri" || key == "buffers" || key == "images") && !open.back().insert(key).second) {
                repeated = true;
            }
        }
        return true;
    };
    json doc = json::parse(text, watch, false);
    if (repeated) {
        return fail("'{}' names its files twice", path.filename().string());
    }
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("asset")) {
        return fail("'{}' is not a glTF document", path.filename().string());
    }
    return doc;
}

Result<ModelHeader> readModelHeader(const fs::path& path) {
    ModelHeader h;
    auto doc = readGltfDocument(path, &h.container);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const json& asset = doc->at("asset");
    h.generator = asset.value("generator", std::string{});
    h.version = asset.value("version", std::string{});
    const auto names = [&](const char* key) {
        std::vector<std::string> out;
        if (doc->contains(key) && doc->at(key).is_array()) {
            for (const json& v : doc->at(key)) {
                if (v.is_string()) out.push_back(v.get<std::string>());
            }
        }
        return out;
    };
    h.extensionsUsed = names("extensionsUsed");
    h.extensionsRequired = names("extensionsRequired");
    return h;
}

bool extensionDecodable(const std::string& ext) {
    static const char* const kDecodable[] = {".glb", ".gltf", ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".psd",
                                             ".hdr", ".exr",  ".wav", ".mp3", ".flac", ".aiff", ".aif", ".json"};
    return std::any_of(std::begin(kDecodable), std::end(kDecodable), [&](const char* e) { return ext == e; });
}

ProbeResult probeAsset(const fs::path& file, const std::string& type) {
    ProbeResult out;
    out.decodable = extensionDecodable(lowerExt(file));
    if (type == "texture" || type == "environment") {
        if (auto h = readImageHeader(file)) {
            out.header = h->toJson();
        } else {
            out.headerError = h.error().message;
            out.decodable = false;
        }
    } else if (type == "audio") {
        if (auto h = readAudioHeader(file)) {
            out.header = h->toJson();
        } else {
            out.headerError = h.error().message;
            out.decodable = false;
        }
    } else if (type == "model") {
        if (auto h = readModelHeader(file)) {
            out.header = h->toJson();
        } else {
            out.headerError = h.error().message;
        }
    }
    return out;
}

} // namespace avgen::assets
