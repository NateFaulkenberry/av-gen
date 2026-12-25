#include "params/base_record.hpp"

namespace avgen::params {

BaseRecord::BaseRecord(const ParameterSet& params) {
    pathEnds_.reserve(params.size());
    valueEnds_.reserve(params.size());
    values_.reserve(params.size() * 2);
    paths_.reserve(params.size() * 48);
    for (const IParameter* p : params.ordered()) {
        if (p == nullptr) {
            continue;
        }
        const std::string& path = p->path();
        paths_.insert(paths_.end(), path.begin(), path.end());
        pathEnds_.push_back(paths_.size());
        for (std::size_t i = 0; i < p->componentCount(); ++i) {
            values_.push_back(p->baseComponent(i));
        }
        valueEnds_.push_back(values_.size());
    }
}

std::string_view BaseRecord::path(std::size_t i) const {
    const std::size_t from = i == 0 ? 0 : pathEnds_[i - 1];
    return {paths_.data() + from, pathEnds_[i] - from};
}

std::span<const float> BaseRecord::values(std::size_t i) const {
    const std::size_t from = i == 0 ? 0 : valueEnds_[i - 1];
    return {values_.data() + from, valueEnds_[i] - from};
}

std::size_t BaseRecord::Walk::entryOf(const IParameter& parameter) {
    const std::string_view path = parameter.path();
    if (next_ < record_.size() && record_.path(next_) == path) {
        return next_++;
    }
    if (inStep_ && next_ == record_.size()) {
        return kNone; // every entry was another parameter's, and a set has a path once
    }
    if (inStep_) {
        inStep_ = false;
        index_.reserve(record_.size());
        for (std::size_t i = 0; i < record_.size(); ++i) {
            index_.emplace(record_.path(i), i);
        }
    }
    const auto it = index_.find(path);
    if (it == index_.end()) {
        return kNone;
    }
    next_ = it->second + 1;
    return it->second;
}

RecordedBases::RecordedBases(ParameterSet& params, const BaseRecord& record) {
    BaseRecord::Walk walk(record);
    for (IParameter* p : params.ordered()) {
        const std::size_t entry = p != nullptr ? walk.entryOf(*p) : BaseRecord::kNone;
        if (entry == BaseRecord::kNone) {
            continue;
        }
        const std::span<const float> was = record.values(entry);
        if (was.size() != p->componentCount() || !baseDiffers(*p, was)) {
            continue;
        }
        moved_.push_back(Moved{p, basesOf(*p)});
        for (std::size_t i = 0; i < was.size(); ++i) {
            p->setBaseComponent(i, was[i]);
        }
    }
}

RecordedBases::~RecordedBases() {
    for (const Moved& m : moved_) {
        for (std::size_t i = 0; i < m.now.size(); ++i) {
            m.parameter->setBaseComponent(i, m.now[i]);
        }
    }
}

bool baseDiffers(const IParameter& parameter, std::span<const float> was) {
    for (std::size_t i = 0; i < was.size(); ++i) {
        if (parameter.baseComponent(i) != was[i]) {
            return true;
        }
    }
    return false;
}

std::vector<float> basesOf(const IParameter& parameter) {
    std::vector<float> out(parameter.componentCount());
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = parameter.baseComponent(i);
    }
    return out;
}

} // namespace avgen::params
