#include "core/file_fence.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>

namespace avgen::fence {

namespace fs = std::filesystem;

namespace {

std::atomic<int> gUp{0};
std::mutex gMutex;
std::vector<std::weak_ptr<const Fence>> gFences;

std::vector<Ref> living() {
    std::vector<Ref> out;
    const std::lock_guard lock(gMutex);
    std::erase_if(gFences, [&](const std::weak_ptr<const Fence>& weak) {
        if (auto f = weak.lock()) {
            out.push_back(std::move(f));
            return false;
        }
        return true;
    });
    return out;
}

bool inRoots(const Fence& f, const fs::path& real) {
    return std::ranges::any_of(f.roots, [&](const fs::path& root) { return within(real, root); });
}

bool refusedBy(const Fence& f, const fs::path& real) {
    const std::string key = real.string();
    if (f.allowed.contains(key) || inRoots(f, real)) {
        return false;
    }
    return f.files.contains(key) ||
           std::ranges::any_of(f.folders, [&](const fs::path& folder) { return !f.allowed.contains(folder.string()) && within(real, folder); });
}

std::unexpected<Error> no(const fs::path& path) {
    return fail("'{}' is {}", path.filename().string(), kOutside);
}

} // namespace

Ref raise(Fence fence) {
    // The count drops with the fence itself, so `any` is right without a lock.
    Ref ref(new Fence(std::move(fence)), [](const Fence* f) {
        gUp.fetch_sub(1);
        delete f;
    });
    gUp.fetch_add(1);
    const std::lock_guard lock(gMutex);
    std::erase_if(gFences, [&](const std::weak_ptr<const Fence>& weak) {
        const Ref was = weak.lock();
        return !was || (!ref->of.empty() && was->of == ref->of);
    });
    gFences.push_back(ref);
    return ref;
}

fs::path realName(const fs::path& path) {
    std::error_code ec;
    const fs::path abs = fs::absolute(path, ec);
    fs::path real = fs::weakly_canonical(ec ? path : abs, ec);
    return ec ? abs.lexically_normal() : real;
}

bool within(const fs::path& file, const fs::path& folder) {
    if (folder.empty()) {
        return false;
    }
    auto f = file.begin();
    for (const fs::path& part : folder) {
        if (part.empty()) { // a trailing separator
            continue;
        }
        if (f == file.end() || *f != part) {
            return false;
        }
        ++f;
    }
    return true;
}

bool any() { return gUp.load(std::memory_order_relaxed) > 0; }

bool refused(const fs::path& path) {
    if (!any() || path.empty()) {
        return false;
    }
    const fs::path real = realName(path);
    return std::ranges::any_of(living(), [&](const Ref& f) { return refusedBy(*f, real); });
}

Result<void> admit(const fs::path& path) {
    if (refused(path)) {
        return no(path);
    }
    return {};
}

bool fenced(const fs::path& file) {
    if (!any()) {
        return false;
    }
    const fs::path real = realName(file);
    return std::ranges::any_of(living(), [&](const Ref& f) { return inRoots(*f, real); });
}

Result<void> admitFrom(const fs::path& file, const fs::path& named) {
    if (!any()) {
        return {};
    }
    const fs::path from = realName(file);
    const fs::path real = realName(named);
    for (const Ref& f : living()) {
        if (refusedBy(*f, real) || (inRoots(*f, from) && !inRoots(*f, real) && !f->allowed.contains(real.string()))) {
            return no(named);
        }
    }
    return {};
}

} // namespace avgen::fence
