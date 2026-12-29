#include "core/mip_prep.hpp"

#include "core/image_mips.hpp"

#include <algorithm>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace avgen::image {

MipPrep::MipPrep(std::vector<MipSource> sources, unsigned threads)
    : sources_(std::move(sources)), chains_(sources_.size()) {
    left_ = sources_.size();
    if (threads == 0) {
        const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
        threads = std::clamp(cores / 2, 1u, 4u);
    }
    threads = static_cast<unsigned>(std::min<std::size_t>(threads, sources_.size()));
    workers_.reserve(threads);
    for (unsigned i = 0; i < threads; ++i) {
        workers_.emplace_back([this] { work(); });
    }
}

MipPrep::~MipPrep() {
    stop_ = true;
    for (std::thread& t : workers_) {
        t.join();
    }
}

void MipPrep::wait() const {
    for (std::size_t left = left_.load(std::memory_order_acquire); left != 0;
         left = left_.load(std::memory_order_acquire)) {
        left_.wait(left, std::memory_order_acquire);
    }
}

void MipPrep::work() {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); // behind the window's thread
#endif
    for (std::size_t slot = next_++; slot < sources_.size() && !stop_; slot = next_++) {
        const MipSource& s = sources_[slot];
        if (s.level0 != nullptr) {
            Chain& out = chains_[slot];
            std::uint32_t w = s.width;
            std::uint32_t h = s.height;
            while ((w > 1 || h > 1) && !stop_) {
                const std::uint32_t dw = std::max(1u, w / 2);
                const std::uint32_t dh = std::max(1u, h / 2);
                out.push_back(downsampleRgba8(out.empty() ? *s.level0 : out.back(), w, h, dw, dh, s.srgb));
                w = dw;
                h = dh;
            }
        }
        left_.fetch_sub(1, std::memory_order_release);
        left_.notify_all();
    }
}

} // namespace avgen::image
