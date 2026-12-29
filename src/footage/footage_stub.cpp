// Footage on a platform without AVFoundation and Vision: every call says so (see footage.hpp).

#include "footage/footage.hpp"

namespace avgen::footage {

namespace {
constexpr const char* kWhy = "reading filmed footage needs macOS";
} // namespace

Result<Info> inspect(const std::filesystem::path&) { return fail("{}", kWhy); }
Result<std::vector<Picture>> stills(const std::filesystem::path&, const std::vector<double>&, std::uint32_t) { return fail("{}", kWhy); }
Result<std::size_t> read(const std::filesystem::path&, double, double, double, std::uint32_t, const std::function<bool(std::size_t, const Picture&)>&) {
    return fail("{}", kWhy);
}
Result<std::size_t> readAt(const std::filesystem::path&, const std::vector<double>&, std::uint32_t, const std::function<bool(std::size_t, const Picture&)>&) {
    return fail("{}", kWhy);
}
Result<void> sideBySide(const std::filesystem::path&, const std::filesystem::path&, const std::vector<double>&, const std::filesystem::path&, const std::vector<double>&,
                        double, std::uint32_t, const std::function<bool(double)>&) {
    return fail("{}", kWhy);
}
Result<Sighting> findPerson(const Picture&, bool) { return fail("{}", kWhy); }
Result<void> writeSheet(const std::filesystem::path&, const std::vector<SheetCell>&, std::uint32_t, std::uint32_t) { return fail("{}", kWhy); }

void failReadersForTest(std::size_t, int) {}

} // namespace avgen::footage
