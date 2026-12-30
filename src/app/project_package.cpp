#include "app/project_package.hpp"

#include "api/open_for_write.hpp"
#include "params/serialization.hpp"

#include <nlohmann/json.hpp>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>

namespace avgen::app::package {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Without the closing slash, which makes a folder's own name empty.
fs::path named(const fs::path& p) {
    const fs::path normal = p.lexically_normal();
    return normal.has_filename() ? normal : normal.parent_path();
}

bool isFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

// The file the record names, when it is a file of the package itself and is there.
std::optional<fs::path> recorded(const fs::path& folder) {
    std::ifstream in(recordFile(folder));
    if (!in) {
        return std::nullopt;
    }
    const json record = json::parse(in, nullptr, false);
    if (!record.is_object() || !record.contains("project") || !record["project"].is_string()) {
        return std::nullopt;
    }
    const fs::path name = record["project"].get<std::string>();
    if (name.empty() || name != name.filename() || name == ".." || name == ".") {
        return std::nullopt;
    }
    const fs::path file = folder / name;
    return isFile(file) ? std::optional(file) : std::nullopt;
}

bool couldBeProject(const fs::path& file) {
    const std::string name = lower(file.filename().string());
    return !name.starts_with('.') && name.ends_with(".json") && !name.ends_with(".scene.json") &&
           !name.ends_with(".recovery.json") && !name.ends_with(".recipe.json");
}

bool saysProject(const fs::path& file) {
    std::ifstream in(file);
    const json doc = json::parse(in, nullptr, false);
    const auto format = doc.is_object() ? doc.find("format") : doc.end();
    return doc.is_object() && format != doc.end() && format->is_string() &&
           format->get<std::string>() == params::kProjectFormatName;
}

} // namespace

bool isPackage(const fs::path& path) { return lower(named(path).extension().string()) == kExtension; }

Reveal revealOf(const fs::path& file) {
    std::error_code ec;
    fs::path at = named(file);
    if (fs::exists(at, ec)) {
        return {at, true};
    }
    while (at.has_relative_path() && !fs::exists(at, ec)) {
        at = at.parent_path();
    }
    return {at, isPackage(at)};
}

fs::path packageOf(const fs::path& projectFile) {
    const fs::path folder = projectFile.lexically_normal().parent_path();
    return isPackage(folder) ? folder : fs::path();
}

std::string composed(const std::string& text) {
#ifdef __APPLE__
    if (std::ranges::all_of(text, [](unsigned char c) { return c < 0x80; })) {
        return text;
    }
    const auto length = static_cast<CFIndex>(text.size());
    CFMutableStringRef made = nullptr;
    if (CFStringRef given = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()), length, kCFStringEncodingUTF8, 0)) {
        made = CFStringCreateMutableCopy(nullptr, 0, given);
        CFRelease(given);
    }
    if (made == nullptr) {
        return text; // not UTF-8
    }
    CFStringNormalize(made, kCFStringNormalizationFormC);
    std::string out(static_cast<std::size_t>(CFStringGetMaximumSizeForEncoding(CFStringGetLength(made), kCFStringEncodingUTF8)) + 1, '\0');
    const bool ok = CFStringGetCString(made, out.data(), static_cast<CFIndex>(out.size()), kCFStringEncodingUTF8) != 0;
    CFRelease(made);
    return ok ? std::string(out.c_str()) : text;
#else
    return text;
#endif
}

std::string shownName(const fs::path& project) {
    if (isPackage(project)) {
        return composed(named(project).stem().string());
    }
    const fs::path package = packageOf(project);
    return composed(package.empty() ? project.stem().string() : package.stem().string());
}

fs::path shownItem(const fs::path& projectFile) {
    const fs::path package = packageOf(projectFile);
    return package.empty() ? projectFile : package;
}

fs::path shownFolder(const fs::path& projectFile) { return shownItem(projectFile).parent_path(); }

fs::path recordFile(const fs::path& package) { return package / ".avgen" / "package.json"; }

std::vector<fs::path> projectsIn(const fs::path& folder) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (couldBeProject(it->path()) && isFile(it->path()) && saysProject(it->path())) {
            found.push_back(it->path());
        }
    }
    std::ranges::sort(found);
    return found;
}

Result<fs::path> projectFileIn(const fs::path& given) {
    const fs::path folder = named(given);
    if (auto file = recorded(folder)) {
        return *file;
    }
    const std::string own = isPackage(folder) ? folder.stem().string() : folder.filename().string();
    if (const fs::path file = folder / (own + ".json"); !own.empty() && isFile(file)) {
        return file;
    }
    std::error_code ec;
    if (fs::directory_iterator readable(folder, ec); ec) {
        return fail("'{}' cannot be read: {}", folder.string(), ec.message());
    }
    const std::vector<fs::path> found = projectsIn(folder);
    if (found.empty()) {
        return fail("There is no project in '{}'", folder.string());
    }
    if (found.size() > 1) {
        std::string names;
        for (const fs::path& f : found) {
            names += (names.empty() ? "" : ", ") + f.filename().string();
        }
        return fail("'{}' holds more than one project: {}. Open one of them by its own file.", folder.string(), names);
    }
    return found.front();
}

Result<fs::path> projectFileOf(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) ? projectFileIn(path) : Result<fs::path>(path);
}

Result<void> keepRecord(const fs::path& projectFile) {
    const fs::path package = packageOf(projectFile);
    if (package.empty() || recorded(package)) {
        return {};
    }
    const fs::path file = recordFile(package);
    std::error_code ec;
    fs::create_directory(file.parent_path(), ec); // never the package itself: one that was moved away stays away
    if (ec) {
        return fail("cannot write '{}': {}", file.string(), ec.message());
    }
    const json record{{"format", kRecordFormat}, {"version", kRecordVersion}, {"project", projectFile.filename().string()}};
    return api::writeFileAtomic(file, record.dump(2) + "\n");
}

} // namespace avgen::app::package
