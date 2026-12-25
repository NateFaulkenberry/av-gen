#pragma once

// The base value of every parameter at one moment (ADR-3244): what an edit is measured against. Flat, because a scene can
// have tens of thousands of parameters and an edit reads all of them several times: one block of paths, one of values.
//
// The record owns what it holds and keeps no pointer to a parameter, so parameters may be registered, removed and
// registered again under the same path while it lives. It is walked in step with the set, which keeps the order of
// registration, so the usual edit needs no look-up; where the two differ, a path is looked up in an index built then.

#include "params/parameter_set.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace avgen::params {

class BaseRecord {
public:
    BaseRecord() = default;
    explicit BaseRecord(const ParameterSet& params);

    [[nodiscard]] std::size_t size() const { return pathEnds_.size(); }
    [[nodiscard]] std::string_view path(std::size_t i) const;
    [[nodiscard]] std::span<const float> values(std::size_t i) const;

    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

    // Finds the entries of a set's parameters, fastest when asked in the set's own order.
    class Walk {
    public:
        explicit Walk(const BaseRecord& record) : record_(record) {}
        [[nodiscard]] std::size_t entryOf(const IParameter& parameter); // kNone: not there when the record was made

    private:
        const BaseRecord& record_;
        std::size_t next_ = 0;
        bool inStep_ = true; // every entry before `next_` was found
        std::unordered_map<std::string_view, std::size_t> index_;
    };

private:
    std::vector<char> paths_;
    std::vector<std::size_t> pathEnds_;
    std::vector<float> values_;
    std::vector<std::size_t> valueEnds_;
};

// While this lives, every parameter that `record` knows (and that still has as many components) has the base it had then.
class RecordedBases {
public:
    RecordedBases(ParameterSet& params, const BaseRecord& record);
    ~RecordedBases();
    RecordedBases(const RecordedBases&) = delete;
    RecordedBases& operator=(const RecordedBases&) = delete;
    [[nodiscard]] bool anyMoved() const { return !moved_.empty(); }

private:
    struct Moved {
        IParameter* parameter;
        std::vector<float> now;
    };
    std::vector<Moved> moved_;
};

// Whether `parameter`'s base differs from `was`, which has its component count.
[[nodiscard]] bool baseDiffers(const IParameter& parameter, std::span<const float> was);
[[nodiscard]] std::vector<float> basesOf(const IParameter& parameter);

} // namespace avgen::params
