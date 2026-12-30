#pragma once

// ADR-3411: a project package. `Name.avgen` is a project folder that macOS shows as one file; inside it is the same
// folder a project always was. Everything that turns a path into a project file, or a project file into the name a
// person reads, asks here, for packages and plain project folders alike.
//
// The package's name is the project's name. The files inside keep the names they were saved with when the package is
// renamed in Finder, so `.avgen/package.json` says which of them is the project.

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app::package {

inline constexpr std::string_view kExtension = ".avgen";
inline constexpr const char* kRecordFormat = "avgen-package";
inline constexpr int kRecordVersion = 1;

// Whether the path is named as a package (`Name.avgen`, any case, with or without a closing slash). The disk is not asked:
// a package that is gone is still one.
[[nodiscard]] bool isPackage(const std::filesystem::path& path);
// The package a project file sits directly in; empty for a file in a plain folder.
[[nodiscard]] std::filesystem::path packageOf(const std::filesystem::path& projectFile);

// The text with each accent joined to its letter. Finder hands names over with them apart, and Studio's fonts draw those as
// two characters.
[[nodiscard]] std::string composed(const std::string& text);

// What a person calls the project: the package's name, or the file's in a plain folder. Also takes the package itself.
[[nodiscard]] std::string shownName(const std::filesystem::path& project);
// The one item Finder shows for it: the package, or the project file in a plain folder.
[[nodiscard]] std::filesystem::path shownItem(const std::filesystem::path& projectFile);
// The folder that item is in.
[[nodiscard]] std::filesystem::path shownFolder(const std::filesystem::path& projectFile);

// What Show in Finder does for a file: `select` it in its folder, or open the folder. A package is always selected, as
// opening one opens the project. For a file that is not there it is the nearest folder that is.
struct Reveal {
    std::filesystem::path item;
    bool select = true;
};
[[nodiscard]] Reveal revealOf(const std::filesystem::path& file);

// `.avgen/package.json` in the package.
[[nodiscard]] std::filesystem::path recordFile(const std::filesystem::path& package);
// The project file of a project folder, package or plain: the one the record names, then the one named as the folder, then
// the only project in it. More than one and none named: refused, with their names.
[[nodiscard]] Result<std::filesystem::path> projectFileIn(const std::filesystem::path& folder);
// Every project directly in the folder, sorted: what the last rule looks at.
[[nodiscard]] std::vector<std::filesystem::path> projectsIn(const std::filesystem::path& folder);
// A path a person or a program handed over: a folder gives its project file, anything else is returned as it is.
[[nodiscard]] Result<std::filesystem::path> projectFileOf(const std::filesystem::path& path);

// After `projectFile` was written: the package says which file is its project. Does nothing in a plain folder, or while the
// record names a file that is there.
[[nodiscard]] Result<void> keepRecord(const std::filesystem::path& projectFile);

} // namespace avgen::app::package
