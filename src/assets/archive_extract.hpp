#pragma once

// Unpacking an attached archive (ADR-3088).
//
// A .zip, .tar, .tar.gz/.tgz, .tar.bz2/.tbz2, .7z or .rar the person attaches is unpacked into a folder of its own
// (Create puts it at references/<archive name>/, the archive kept beside it). The archive is untrusted, so:
//
//   - it is read with the system's libarchive (macOS ships it in /usr/lib; no download), and only with the reader its
//     extension names;
//   - an entry whose path is absolute, has a `..` component or a drive letter refuses the WHOLE archive (zip-slip);
//   - symbolic links, hard links and device, FIFO and socket entries are skipped (and listed as skipped);
//   - limits on the total unpacked size, one file's size, the number of entries and the unpacked-to-packed ratio (a zip
//     bomb) are counted on the bytes actually written, not on what the headers claim; going over one refuses the archive;
//   - a password-protected entry refuses the archive;
//   - files are written 0644 and folders 0755 (no executable bit survives), never through a link (O_NOFOLLOW, O_EXCL);
//   - names are made safe: Unicode NFC, control characters and `:` replaced, `__MACOSX/` and `.DS_Store` dropped; two
//     names that differ only by case or Unicode form (one file on a case-insensitive APFS volume) are both kept, the later
//     one renamed "<name>-2<ext>";
//   - it is unpacked into a hidden temporary folder beside the destination and moved into place only when everything
//     succeeded, so a refusal never leaves a half-unpacked folder; the destination must not exist (the caller numbers it).

#include "core/error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::assets {

struct ArchiveLimits {
    std::uint64_t maxTotalBytes = 4ull << 30; // 4 GiB unpacked in all
    std::uint64_t maxFileBytes = 2ull << 30;  // 2 GiB for any one file
    std::size_t maxEntries = 10'000;          // entries of every kind, skipped ones included
    double maxRatio = 200.0;                  // unpacked bytes per byte of the archive file...
    std::uint64_t ratioFloorBytes = 32ull << 20; // ...once more than 32 MiB has been unpacked
    std::size_t maxDepth = 32;                // folders deep
    std::size_t maxNameBytes = 255;           // one path component, in UTF-8
};

struct ArchiveSkip {
    std::string name; // as the archive names it
    std::string why;  // "a symbolic link", "a hard link", "a device or special file", "macOS metadata"
};

struct UnpackedArchive {
    std::filesystem::path folder;              // the destination
    std::vector<std::filesystem::path> files;  // relative to `folder`, in archive order, "/" separators
    std::vector<ArchiveSkip> skipped;
    std::uint64_t bytes = 0;
    std::size_t renamed = 0; // names changed to avoid a collision
};

// By extension, case-insensitively: .zip .tar .tar.gz .tgz .tar.bz2 .tbz2 .tbz .7z .rar.
[[nodiscard]] bool isArchiveFile(const std::filesystem::path& file);
// The name without its archive extension: "refs.tar.gz" -> "refs". Never empty ("archive").
[[nodiscard]] std::string archiveStem(const std::filesystem::path& file);

// Unpacks `archive` into `destination` (which must not exist; its parent must). On any refusal nothing is left behind
// and the message says why in words for the person ("refs.zip was not unpacked: ..."). `cancel`, when set, stops it the
// same way.
[[nodiscard]] Result<UnpackedArchive> unpackArchive(const std::filesystem::path& archive,
                                                    const std::filesystem::path& destination,
                                                    const ArchiveLimits& limits = {},
                                                    const std::atomic<bool>* cancel = nullptr);

// The libarchive this build runs ("libarchive 3.7.4 zlib/..."), for the log and the tests.
[[nodiscard]] std::string archiveLibraryVersion();

} // namespace avgen::assets
