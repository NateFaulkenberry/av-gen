#pragma once

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

namespace avgen::core {

// An append-only list whose snapshots share its chunks.
template <typename T, std::size_t N = 256>
class ChunkedList {
public:
    [[nodiscard]] std::size_t size() const { return size_; }
    [[nodiscard]] bool empty() const { return size_ == 0; }
    [[nodiscard]] const T& operator[](std::size_t i) const { return (*chunks_[i / N])[i % N]; }
    [[nodiscard]] T& edit(std::size_t i) { return own(i / N)[i % N]; }
    void push(T value) {
        if (size_ % N == 0) {
            chunks_.push_back(std::make_shared<std::vector<T>>());
            chunks_.back()->reserve(N);
        }
        own(size_ / N).push_back(std::move(value));
        ++size_;
    }
    // Lets go of the oldest `N` when there are more than `keep` of them; whoever holds a snapshot still has them.
    void trim(std::size_t keep) {
        while (size_ > keep + N) {
            chunks_.erase(chunks_.begin());
            size_ -= N;
        }
    }
    void clear() {
        chunks_.clear();
        size_ = 0;
    }
    // What a snapshot of this adds to memory: its last chunk will be copied, the others are shared.
    [[nodiscard]] std::size_t snapshotBytes() const {
        return chunks_.size() * sizeof(chunks_[0]) + (chunks_.empty() ? 0 : N * sizeof(T));
    }
    [[nodiscard]] bool operator==(const ChunkedList& o) const {
        if (size_ != o.size_) {
            return false;
        }
        for (std::size_t c = 0; c < chunks_.size(); ++c) {
            if (chunks_[c] != o.chunks_[c] && *chunks_[c] != *o.chunks_[c]) {
                return false;
            }
        }
        return true;
    }

private:
    [[nodiscard]] std::vector<T>& own(std::size_t c) {
        if (chunks_[c].use_count() > 1) {
            auto copy = std::make_shared<std::vector<T>>();
            copy->reserve(N);
            *copy = *chunks_[c];
            chunks_[c] = std::move(copy);
        }
        return *chunks_[c];
    }
    std::vector<std::shared_ptr<std::vector<T>>> chunks_;
    std::size_t size_ = 0;
};

} // namespace avgen::core
