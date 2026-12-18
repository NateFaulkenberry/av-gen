#include "assets/archive_extract.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <random>
#include <set>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h> // renamex_np
#endif

// The system libarchive (ADR-3088). macOS ships /usr/lib/libarchive.2.dylib and its .tbd in the SDK, but no header, so
// the few calls used here are declared from libarchive 3's public C API (archive.h, archive_entry.h), which has kept
// these signatures and values since 3.0. Only opaque pointers and plain integers cross the boundary.
extern "C" {
struct archive;
struct archive_entry;
struct archive* archive_read_new(void);
int archive_read_support_filter_none(struct archive*);
int archive_read_support_filter_gzip(struct archive*);
int archive_read_support_filter_bzip2(struct archive*);
int archive_read_support_format_zip(struct archive*);
int archive_read_support_format_tar(struct archive*);
int archive_read_support_format_gnutar(struct archive*);
int archive_read_support_format_7zip(struct archive*);
int archive_read_support_format_rar(struct archive*);
int archive_read_support_format_rar5(struct archive*);
int archive_read_open_filename(struct archive*, const char* filename, size_t blockSize);
int archive_read_next_header(struct archive*, struct archive_entry**);
ssize_t archive_read_data(struct archive*, void*, size_t);
int archive_read_data_skip(struct archive*);
int archive_read_free(struct archive*);
const char* archive_error_string(struct archive*);
const char* archive_version_details(void);
const char* archive_entry_pathname(struct archive_entry*);
const char* archive_entry_pathname_utf8(struct archive_entry*);
mode_t archive_entry_filetype(struct archive_entry*);
int64_t archive_entry_size(struct archive_entry*);
int archive_entry_size_is_set(struct archive_entry*);
const char* archive_entry_hardlink(struct archive_entry*);
int archive_entry_is_encrypted(struct archive_entry*);
time_t archive_entry_mtime(struct archive_entry*);
int archive_entry_mtime_is_set(struct archive_entry*);
}

namespace avgen::assets {
namespace fs = std::filesystem;

namespace {

constexpr int kArchiveOk = 0;
constexpr int kArchiveEof = 1;
constexpr int kArchiveWarn = -20;
constexpr mode_t kIfMt = 0170000;
constexpr mode_t kIfReg = 0100000;
constexpr mode_t kIfDir = 0040000;
constexpr mode_t kIfLnk = 0120000;

std::string lowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

enum class Kind { None, Zip, Tar, TarGz, TarBz2, SevenZip, Rar };

Kind kindOf(const fs::path& file) {
    const std::string n = lowerAscii(file.filename().string());
    const auto ends = [&n](std::string_view suffix) { return n.size() > suffix.size() && n.ends_with(suffix); };
    if (ends(".tar.gz") || ends(".tgz")) return Kind::TarGz;
    if (ends(".tar.bz2") || ends(".tbz2") || ends(".tbz")) return Kind::TarBz2;
    if (ends(".tar")) return Kind::Tar;
    if (ends(".zip")) return Kind::Zip;
    if (ends(".7z")) return Kind::SevenZip;
    if (ends(".rar")) return Kind::Rar;
    return Kind::None;
}

// Unicode NFC (APFS keeps a name's bytes but compares them normalisation-insensitively) and, for collisions, the
// case-folded form. Invalid UTF-8 is replaced byte by byte.
std::string validUtf8(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        bool ok = n > 0 && i + n <= s.size();
        for (std::size_t k = 1; ok && k < n; ++k) {
            ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        }
        if (!ok) {
            out += '_';
            ++i;
            continue;
        }
        out.append(s.substr(i, n));
        i += n;
    }
    return out;
}

#if defined(__APPLE__)
std::string cfTransform(const std::string& utf8, bool fold) {
    CFStringRef str = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(utf8.data()),
                                              static_cast<CFIndex>(utf8.size()), kCFStringEncodingUTF8, false);
    if (str == nullptr) {
        return fold ? lowerAscii(utf8) : utf8;
    }
    CFMutableStringRef m = CFStringCreateMutableCopy(nullptr, 0, str);
    CFRelease(str);
    CFStringNormalize(m, kCFStringNormalizationFormC);
    if (fold) {
        CFStringFold(m, kCFCompareCaseInsensitive, nullptr);
        CFStringNormalize(m, kCFStringNormalizationFormC);
    }
    const CFIndex length = CFStringGetLength(m);
    CFIndex bytes = 0;
    CFStringGetBytes(m, CFRangeMake(0, length), kCFStringEncodingUTF8, '_', false, nullptr, 0, &bytes);
    std::string out(static_cast<std::size_t>(bytes), '\0');
    CFStringGetBytes(m, CFRangeMake(0, length), kCFStringEncodingUTF8, '_', false, reinterpret_cast<UInt8*>(out.data()),
                     bytes, nullptr);
    CFRelease(m);
    return out;
}
std::string nfc(const std::string& s) { return cfTransform(s, false); }
std::string folded(const std::string& s) { return cfTransform(s, true); }
#else
std::string nfc(const std::string& s) { return s; }
std::string folded(const std::string& s) { return lowerAscii(s); }
#endif

// One path component made safe to write: control characters and ':' become '_', NFC. Empty for "" and ".".
std::string safeComponent(const std::string& raw) {
    std::string c;
    for (const char ch : raw) {
        const auto u = static_cast<unsigned char>(ch);
        c += (u < 0x20 || u == 0x7f || ch == ':') ? '_' : ch;
    }
    c = nfc(validUtf8(c));
    return c == "." ? std::string{} : c;
}

// "4 GB", "2 MB", "1000 bytes": a limit as a person reads it.
std::string sizeText(std::uint64_t bytes) {
    constexpr std::uint64_t kKiB = 1024, kMiB = kKiB * 1024, kGiB = kMiB * 1024;
    if (bytes >= kGiB && bytes % kGiB == 0) {
        return fmt::format("{} GB", bytes / kGiB);
    }
    if (bytes >= kMiB) {
        return fmt::format("{:.0f} MB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    }
    if (bytes >= kKiB) {
        return fmt::format("{:.0f} KB", static_cast<double>(bytes) / static_cast<double>(kKiB));
    }
    return fmt::format("{} bytes", bytes);
}

std::string withSuffix(const std::string& name, int n) {
    const fs::path p(name);
    const std::string ext = p.has_extension() && p.stem() != "" ? p.extension().string() : std::string{};
    const std::string stem = name.substr(0, name.size() - ext.size());
    return fmt::format("{}-{}{}", stem, n, ext);
}

struct Unpacker {
    const fs::path& archive;
    const fs::path temp;
    const ArchiveLimits& limits;
    const std::atomic<bool>* cancel;
    std::uint64_t archiveBytes = 1;
    UnpackedArchive out;
    // Folded relative path -> what is there (its written path, and whether it is a folder).
    std::map<std::string, std::pair<std::string, bool>> taken;

    std::string name() const { return archive.filename().string(); }

    Result<void> refuse(std::string why) const { return fail("{} was not unpacked: {}", name(), why); }

    // The written relative path for `components` (folders merged by folded name, a file renamed on a collision).
    Result<std::string> place(const std::vector<std::string>& components, bool directory) {
        std::string written;
        std::string key;
        for (std::size_t i = 0; i < components.size(); ++i) {
            const bool last = i + 1 == components.size();
            const bool wantDir = !last || directory;
            std::string comp = components[i];
            bool renamedHere = false;
            for (int n = 2;; ++n) {
                const std::string candidateKey = key + "/" + folded(comp);
                const auto it = taken.find(candidateKey);
                if (it == taken.end()) {
                    taken[candidateKey] = {written + (written.empty() ? "" : "/") + comp, wantDir};
                    break;
                }
                if (wantDir && it->second.second) {
                    comp = fs::path(it->second.first).filename().string(); // the same folder, as first written
                    break;
                }
                if (n > 9999) {
                    return std::unexpected(refuse("too many names collide").error());
                }
                comp = withSuffix(components[i], n);
                if (!renamedHere) {
                    renamedHere = true;
                    ++out.renamed; // once per renamed entry, however many numbers it tried
                }
            }
            key += "/" + folded(comp);
            written += (written.empty() ? "" : "/") + comp;
        }
        return written;
    }

    Result<void> checkTotals(std::uint64_t written) const {
        if (written > limits.maxTotalBytes) {
            return refuse(fmt::format("it unpacks to more than {}", sizeText(limits.maxTotalBytes)));
        }
        if (written > limits.ratioFloorBytes &&
            static_cast<double>(written) > limits.maxRatio * static_cast<double>(archiveBytes)) {
            return refuse(fmt::format("it unpacks to more than {:.0f} times its own size (a zip bomb?)", limits.maxRatio));
        }
        return {};
    }

    Result<void> writeFile(struct archive* a, const std::string& rel, struct archive_entry* entry) {
        const fs::path target = temp / rel;
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        if (ec) {
            return refuse(fmt::format("a folder could not be made ({})", ec.message()));
        }
        const int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0) {
            return refuse(fmt::format("{} could not be written ({})", rel, std::strerror(errno)));
        }
        std::vector<char> buffer(1 << 16);
        std::uint64_t fileBytes = 0;
        Result<void> result;
        for (;;) {
            if (cancel != nullptr && cancel->load()) {
                result = refuse("it was cancelled");
                break;
            }
            const ssize_t n = archive_read_data(a, buffer.data(), buffer.size());
            if (n == 0) {
                break;
            }
            if (n < 0) {
                const char* e = archive_error_string(a);
                result = refuse(fmt::format("{} could not be read ({})", rel, e != nullptr ? e : "a damaged archive"));
                break;
            }
            fileBytes += static_cast<std::uint64_t>(n);
            out.bytes += static_cast<std::uint64_t>(n);
            if (fileBytes > limits.maxFileBytes) {
                result = refuse(fmt::format("{} is larger than {}", rel, sizeText(limits.maxFileBytes)));
                break;
            }
            if (auto t = checkTotals(out.bytes); !t) {
                result = t;
                break;
            }
            std::size_t done = 0;
            while (done < static_cast<std::size_t>(n)) {
                const ssize_t w = ::write(fd, buffer.data() + done, static_cast<std::size_t>(n) - done);
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                if (w <= 0) {
                    result = refuse(fmt::format("{} could not be written ({})", rel, std::strerror(errno)));
                    break;
                }
                done += static_cast<std::size_t>(w);
            }
            if (!result) {
                break;
            }
        }
        if (result && archive_entry_mtime_is_set(entry) != 0) {
            const time_t mtime = archive_entry_mtime(entry);
            if (mtime > 0) {
                const struct timespec times[2] = {{0, UTIME_OMIT}, {mtime, 0}};
                (void)::futimens(fd, times);
            }
        }
        ::close(fd);
        return result;
    }

    Result<void> run() {
        struct stat st {};
        if (::stat(archive.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            return refuse("it is not a file");
        }
        archiveBytes = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(st.st_size));
        struct archive* a = archive_read_new();
        if (a == nullptr) {
            return refuse("the archive reader could not start");
        }
        switch (kindOf(archive)) {
        case Kind::Zip: archive_read_support_format_zip(a); break;
        case Kind::Tar:
            archive_read_support_filter_none(a);
            archive_read_support_format_tar(a);
            archive_read_support_format_gnutar(a);
            break;
        case Kind::TarGz:
            archive_read_support_filter_gzip(a);
            archive_read_support_format_tar(a);
            archive_read_support_format_gnutar(a);
            break;
        case Kind::TarBz2:
            archive_read_support_filter_bzip2(a);
            archive_read_support_format_tar(a);
            archive_read_support_format_gnutar(a);
            break;
        case Kind::SevenZip: archive_read_support_format_7zip(a); break;
        case Kind::Rar:
            archive_read_support_format_rar(a);
            archive_read_support_format_rar5(a);
            break;
        case Kind::None: archive_read_free(a); return refuse("it is not an archive AV Gen unpacks");
        }
        Result<void> r = entries(a);
        archive_read_free(a);
        return r;
    }

    Result<void> entries(struct archive* a) {
        if (archive_read_open_filename(a, archive.c_str(), 1 << 16) != kArchiveOk) {
            const char* e = archive_error_string(a);
            return refuse(fmt::format("it could not be opened ({})", e != nullptr ? e : "not a readable archive"));
        }
        std::size_t count = 0;
        for (;;) {
            if (cancel != nullptr && cancel->load()) {
                return refuse("it was cancelled");
            }
            struct archive_entry* entry = nullptr;
            const int rc = archive_read_next_header(a, &entry);
            if (rc == kArchiveEof) {
                break;
            }
            if (rc != kArchiveOk && rc != kArchiveWarn) {
                const char* e = archive_error_string(a);
                return refuse(fmt::format("it is damaged ({})", e != nullptr ? e : "an unreadable entry"));
            }
            if (++count > limits.maxEntries) {
                return refuse(fmt::format("it holds more than {} entries", limits.maxEntries));
            }
            const char* utf8 = archive_entry_pathname_utf8(entry);
            const char* raw = utf8 != nullptr ? utf8 : archive_entry_pathname(entry);
            const std::string path = raw != nullptr ? raw : "";
            // Zip-slip: an absolute path, a drive letter or a `..` anywhere refuses the whole archive.
            std::string slashed = path;
            std::replace(slashed.begin(), slashed.end(), '\\', '/');
            if (slashed.empty()) {
                return refuse("an entry has no name");
            }
            if (slashed.front() == '/' || (slashed.size() > 1 && slashed[1] == ':' && std::isalpha(static_cast<unsigned char>(slashed[0])) != 0)) {
                return refuse(fmt::format("the entry {} names an absolute path", path));
            }
            std::vector<std::string> components;
            std::size_t start = 0;
            while (start <= slashed.size()) {
                const std::size_t slash = slashed.find('/', start);
                const std::string part = slashed.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
                if (part == "..") {
                    return refuse(fmt::format("the entry {} climbs out of its folder (..)", path));
                }
                const std::string safe = safeComponent(part);
                if (!safe.empty()) {
                    if (safe.size() > limits.maxNameBytes) {
                        return refuse(fmt::format("the entry {} has a name longer than {} bytes", path, limits.maxNameBytes));
                    }
                    components.push_back(safe);
                }
                if (slash == std::string::npos) {
                    break;
                }
                start = slash + 1;
            }
            const mode_t type = archive_entry_filetype(entry) & kIfMt;
            if (components.empty()) {
                if (type == kIfDir) {
                    continue; // "./"
                }
                return refuse("an entry has no usable name");
            }
            if (components.size() > limits.maxDepth) {
                return refuse(fmt::format("the entry {} is more than {} folders deep", path, limits.maxDepth));
            }
            if (components.front() == "__MACOSX" || components.back() == ".DS_Store" || components.back().starts_with("._")) {
                out.skipped.push_back({path, "macOS metadata"});
                continue;
            }
            if (archive_entry_is_encrypted(entry) > 0) {
                return refuse("it is password-protected");
            }
            if (archive_entry_hardlink(entry) != nullptr) {
                out.skipped.push_back({path, "a hard link"});
                continue;
            }
            if (type == kIfLnk) {
                out.skipped.push_back({path, "a symbolic link"});
                continue;
            }
            if (type == kIfDir) {
                auto rel = place(components, true);
                if (!rel) {
                    return std::unexpected(rel.error());
                }
                std::error_code ec;
                fs::create_directories(temp / *rel, ec);
                continue;
            }
            if (type != kIfReg) {
                out.skipped.push_back({path, "a device or special file"});
                continue;
            }
            if (archive_entry_size_is_set(entry) != 0) {
                const std::int64_t declared = archive_entry_size(entry);
                if (declared > 0 && static_cast<std::uint64_t>(declared) > limits.maxFileBytes) {
                    return refuse(fmt::format("{} is larger than {}", path, sizeText(limits.maxFileBytes)));
                }
                if (declared > 0) {
                    if (auto t = checkTotals(out.bytes + static_cast<std::uint64_t>(declared)); !t) {
                        return t;
                    }
                }
            }
            auto rel = place(components, false);
            if (!rel) {
                return std::unexpected(rel.error());
            }
            if (auto w = writeFile(a, *rel, entry); !w) {
                return w;
            }
            out.files.emplace_back(*rel);
        }
        return {};
    }
};

} // namespace

bool isArchiveFile(const fs::path& file) { return kindOf(file) != Kind::None; }

std::string archiveStem(const fs::path& file) {
    std::string n = file.filename().string();
    const std::string l = lowerAscii(n);
    for (const char* ext : {".tar.gz", ".tar.bz2", ".tgz", ".tbz2", ".tbz", ".tar", ".zip", ".7z", ".rar"}) {
        if (l.size() > std::strlen(ext) && l.ends_with(ext)) {
            n.resize(n.size() - std::strlen(ext));
            break;
        }
    }
    return n.empty() ? std::string("archive") : n;
}

Result<UnpackedArchive> unpackArchive(const fs::path& archive, const fs::path& destination, const ArchiveLimits& limits,
                                      const std::atomic<bool>* cancel) {
    std::error_code ec;
    if (fs::exists(fs::symlink_status(destination, ec))) {
        return fail("{} was not unpacked: {} is already there", archive.filename().string(), destination.filename().string());
    }
    const fs::path parent = destination.parent_path();
    if (!fs::is_directory(parent, ec)) {
        return fail("{} was not unpacked: the folder {} does not exist", archive.filename().string(), parent.string());
    }
    std::random_device rd;
    const fs::path temp = parent / fmt::format(".{}.unpacking-{}-{:08x}", destination.filename().string(), ::getpid(), rd());
    if (!fs::create_directory(temp, ec) || ec) {
        return fail("{} was not unpacked: a temporary folder could not be made ({})", archive.filename().string(),
                    ec ? ec.message() : std::string("it exists"));
    }
    Unpacker u{archive, temp, limits, cancel, 1, {}, {}};
    Result<void> r = u.run();
    if (r) {
#if defined(__APPLE__)
        const int moved = ::renamex_np(temp.c_str(), destination.c_str(), RENAME_EXCL);
#else
        const int moved = fs::exists(destination, ec) ? (errno = EEXIST, -1) : ::rename(temp.c_str(), destination.c_str());
#endif
        if (moved != 0) {
            r = fail("{} was not unpacked: it could not be moved into place ({})", archive.filename().string(),
                     std::strerror(errno));
        }
    }
    if (!r) {
        fs::remove_all(temp, ec);
        return std::unexpected(r.error());
    }
    u.out.folder = destination;
    return u.out;
}

std::string archiveLibraryVersion() {
    const char* v = archive_version_details();
    return v != nullptr ? v : "";
}

} // namespace avgen::assets
