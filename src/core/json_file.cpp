#include "core/json_file.hpp"

#include <fstream>
#include <mutex>
#include <optional>
#include <string>

namespace avgen {
namespace {

struct Slot {
    std::filesystem::path path;
    std::string bytes;
    std::shared_ptr<nlohmann::json> document;
};

std::mutex& slotMutex() {
    static std::mutex mutex;
    return mutex;
}

Slot& slot() {
    static Slot s;
    return s;
}

std::optional<std::string> readBytes(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return std::nullopt;
    }
    // One read of the whole file: a character-at-a-time read of a 22 MB project took 600 ms (measured), more than the
    // parse this slot saves.
    const std::streamoff size = in.tellg();
    if (size < 0) {
        return std::nullopt;
    }
    std::string bytes(static_cast<std::size_t>(size), '\0');
    in.seekg(0);
    in.read(bytes.data(), size);
    if (in.gcount() != size) {
        return std::nullopt;
    }
    return bytes;
}

// The slot's document for `path` when the file still holds the bytes it was parsed from; otherwise a fresh parse, kept.
std::shared_ptr<nlohmann::json> lookup(const std::filesystem::path& path) {
    auto bytes = readBytes(path);
    if (!bytes) {
        return nullptr;
    }
    const std::filesystem::path key = path.lexically_normal();
    {
        const std::lock_guard lock(slotMutex());
        Slot& s = slot();
        if (s.document && s.path == key && s.bytes == *bytes) {
            return s.document;
        }
    }
    auto document = std::make_shared<nlohmann::json>(nlohmann::json::parse(*bytes, nullptr, false));
    const std::lock_guard lock(slotMutex());
    slot() = Slot{key, std::move(*bytes), document};
    return document;
}

} // namespace

std::shared_ptr<const nlohmann::json> readJsonFile(const std::filesystem::path& path) {
    return lookup(path);
}

nlohmann::json takeJsonFile(const std::filesystem::path& path) {
    std::shared_ptr<nlohmann::json> document = lookup(path);
    if (!document) {
        return nlohmann::json(nlohmann::json::value_t::discarded);
    }
    {
        const std::lock_guard lock(slotMutex());
        if (slot().document == document) {
            slot() = Slot{};
        }
    }
    if (document.use_count() == 1) {
        return std::move(*document);
    }
    return *document;
}

void forgetJsonFile() {
    const std::lock_guard lock(slotMutex());
    slot() = Slot{};
}

bool jsonFileHeld() {
    const std::lock_guard lock(slotMutex());
    return slot().document != nullptr;
}

} // namespace avgen
