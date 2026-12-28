#include "ai/profile_answer.hpp"

#include "api/open_for_write.hpp"

#include <fmt/chrono.h>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <vector>

namespace avgen::ai {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::size_t kPasses = 8;
constexpr std::size_t kCandidates = 5;
constexpr std::size_t kWorst = 3;
constexpr std::size_t kComparisons = 4;
constexpr std::size_t kCategories = 10;
constexpr std::size_t kStages = 6;

// The value at `pointer`, or null.
json at(const json& j, const char* pointer) {
    const json::json_pointer p(pointer);
    return j.is_object() && j.contains(p) ? j.at(p) : json(nullptr);
}

void put(json& out, const char* key, json value) {
    if (!value.is_null()) {
        out[key] = std::move(value);
    }
}

json shortText(json v, std::size_t n) {
    if (v.is_string() && v.get_ref<const std::string&>().size() > n) {
        std::string s = v.get<std::string>();
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0U) == 0x80U) {
            --n;
        }
        return s.substr(0, n) + " ...";
    }
    return v;
}

// The named keys of an object, those it has.
json only(const json& from, std::initializer_list<const char*> keys) {
    json out = json::object();
    for (const char* key : keys) {
        if (from.is_object() && from.contains(key)) {
            out[key] = shortText(from.at(key), 200);
        }
    }
    return out;
}

json passes(const json& record) {
    std::vector<json> all;
    if (const json gpu = at(record, "/gpu"); gpu.is_array()) {
        for (const json& category : gpu) {
            for (const json& label : category.value("labels", json::array())) {
                all.push_back({{"pass", label.value("label", std::string())},
                               {"category", category.value("category", std::string())},
                               {"ms", label.value("medianMs", 0.0)}});
            }
        }
    }
    std::stable_sort(all.begin(), all.end(),
                     [](const json& a, const json& b) { return a.at("ms").get<double>() > b.at("ms").get<double>(); });
    all.resize(std::min(all.size(), kPasses));
    return all;
}

// The most expensive entries of a list of {name, medianMs}: a stage nothing timed is left out. Null when there are none.
json largest(const json& list, const char* from, const char* to, std::size_t n) {
    std::vector<json> all;
    if (list.is_array()) {
        for (const json& entry : list) {
            if (const json ms = at(entry, "/medianMs"); ms.is_number()) {
                all.push_back({{to, entry.value(from, std::string())}, {"ms", ms}});
            }
        }
    }
    std::stable_sort(all.begin(), all.end(),
                     [](const json& a, const json& b) { return a.at("ms").get<double>() > b.at("ms").get<double>(); });
    all.resize(std::min(all.size(), n));
    return all.empty() ? json(nullptr) : json(all);
}

json comparison(const json& c) {
    json out = only(c, {"label", "levers", "visualVerdict", "withinSelfDifferenceFloor"});
    put(out, "timing", only(at(c, "/timing"), {"baselineMs", "optimizedMs", "savingMs", "savingPercent", "isResult", "verdict"}));
    return out;
}

class ShortProfile final : public DeferredResult {
public:
    ShortProfile(std::shared_ptr<DeferredResult> inner, fs::path dir, std::string kind)
        : inner_(std::move(inner)), dir_(std::move(dir)), kind_(std::move(kind)) {}

    [[nodiscard]] bool done() const override { return inner_->done(); }
    [[nodiscard]] std::string phase() const override { return inner_->phase(); }
    void cancel() override { inner_->cancel(); }
    [[nodiscard]] Result<json> take() override {
        auto full = inner_->take();
        if (!full) {
            return full;
        }
        record_ = std::move(*full);
        json out = summariseProfile(record_);
        if (const std::string file = keep(); !file.empty()) {
            out["record"] = file;
        } else {
            out["recordNote"] = "the whole record was not kept: save the project first, then profile again";
        }
        return out;
    }
    void settle(app::Engine& engine, const json&) override { inner_->settle(engine, record_); }

private:
    [[nodiscard]] std::string keep() const {
        if (dir_.empty()) {
            return {};
        }
        std::error_code ec;
        fs::create_directories(dir_, ec);
        std::tm tm{};
        const std::time_t now = std::time(nullptr);
        gmtime_r(&now, &tm);
        char stamp[32];
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
        fs::path file = dir_ / fmt::format("{}-{}.json", kind_, stamp);
        for (int n = 2; fs::exists(file, ec) && n < 1000; ++n) {
            file = dir_ / fmt::format("{}-{}-{}.json", kind_, stamp, n);
        }
        // A temporary file then a rename, so a link left under that name is replaced and not written through.
        return api::writeFileAtomic(file, record_.dump(2) + "\n") ? file.string() : std::string();
    }

    std::shared_ptr<DeferredResult> inner_;
    fs::path dir_;
    std::string kind_;
    json record_;
};

} // namespace

json summariseProfile(const json& record) {
    json out = json::object();
    for (const char* key : {"status", "headroom", "summary", "applying", "applyingBasis"}) {
        put(out, key, at(record, (std::string("/") + key).c_str()));
    }
    put(out, "note", at(record, "/contended")); // Studio shared the GPU: said in the answer, not only in the file
    put(out, "percentUnderBudget", at(record, "/frame/budget/percentUnder"));
    put(out, "pictures", at(record, "/pictures"));
    if (const json over = at(record, "/frame/budget/overBudget"); over.is_number()) {
        json slow{{"count", over}};
        put(slow, "of", at(record, "/frame/budget/frames"));
        put(slow, "worstMs", at(record, "/frame/frameMs/max"));
        out["slowFrames"] = std::move(slow);
    }
    put(out, "gpuByCategory", largest(at(record, "/gpu"), "category", "category", kCategories));
    put(out, "cpuByStage", largest(at(record, "/cpu"), "name", "stage", kStages));
    put(out, "verdict", at(record, "/criticalPath/verdict"));
    put(out, "explanation", shortText(at(record, "/criticalPath/explanation"), 300));
    json conditions = json::object();
    for (const char* key : {"mode", "targetFps", "budgetMs", "output", "quality", "startSeconds", "measureSeconds"}) {
        put(conditions, key, at(record, (std::string("/conditions/") + key).c_str()));
    }
    out["conditions"] = std::move(conditions);
    const auto times = [&](const char* name, const std::string& from) {
        json t = json::object();
        put(t, "average", at(record, (from + "/mean").c_str()));
        put(t, "median", at(record, (from + "/p50").c_str()));
        put(t, "p95", at(record, (from + "/p95").c_str()));
        put(t, "worst", at(record, (from + "/max").c_str()));
        if (!t.empty()) {
            out[name] = std::move(t);
        }
    };
    times("frameMs", "/frame/frameMs");
    times("gpuMs", "/frame/gpuMs");
    times("cpuWorkMs", "/frame/cpuWorkMs");
    if (const json mean = at(record, "/frame/frameMs/mean"); mean.is_number() && mean.get<double>() > 0.0) {
        out["averageFps"] = 1000.0 / mean.get<double>();
    }
    put(out, "frameBasis", at(record, "/frame/basis"));
    put(out, "frames", at(record, "/frame/budget/frames"));
    put(out, "framesOverBudget", at(record, "/frame/budget/overBudget"));
    if (json worst = at(record, "/worstFrames"); worst.is_array()) {
        json first = json::array();
        for (std::size_t i = 0; i < worst.size() && i < kWorst; ++i) {
            first.push_back(only(worst[i], {"atSeconds", "frameMs"}));
        }
        out["worstFrames"] = std::move(first);
    }
    out["passes"] = passes(record);
    if (const json candidates = at(record, "/candidates"); candidates.is_array()) {
        json first = json::array();
        for (std::size_t i = 0; i < candidates.size() && i < kCandidates; ++i) {
            json c = only(candidates[i], {"title", "lever", "suggestion", "estimatedSavingMs", "risk"});
            put(c, "measuredSaving", only(at(candidates[i], "/measuredSaving"), {"ms", "verdict"}));
            if (c.at("measuredSaving").empty()) {
                c.erase("measuredSaving");
            }
            first.push_back(std::move(c));
        }
        out["candidates"] = std::move(first);
        out["candidatesInRecord"] = candidates.size();
    }
    if (const json optimization = at(record, "/optimization"); optimization.is_object()) {
        out["optimization"] = only(optimization, {"reached", "alreadyUnder", "chosen", "lowRisk", "decision",
                                                  "baselineMs", "targetMs"});
    }
    if (const json runs = at(record, "/comparisons/runs"); runs.is_array()) {
        json first = json::array();
        for (std::size_t i = 0; i < runs.size() && i < kComparisons; ++i) {
            first.push_back(comparison(runs[i]));
        }
        out["comparisons"] = std::move(first);
    }
    json warnings = json::array();
    if (at(record, "/cold/steadyReached") == json(false)) {
        warnings.push_back("the frame time had not settled when measuring began");
    }
    if (const json n = at(record, "/cold/compilesDuringMeasure"); n.is_number() && n.get<double>() > 0.0) {
        warnings.push_back("shaders compiled while measuring");
    }
    if (!warnings.empty()) {
        out["warnings"] = std::move(warnings);
    }
    return out;
}

std::shared_ptr<DeferredResult> shortProfileResult(std::shared_ptr<DeferredResult> inner, fs::path recordDir,
                                                   std::string kind) {
    return std::make_shared<ShortProfile>(std::move(inner), std::move(recordDir), std::move(kind));
}

} // namespace avgen::ai
