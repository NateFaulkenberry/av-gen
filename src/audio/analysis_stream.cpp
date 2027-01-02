#include "audio/analysis_stream.hpp"

#include <algorithm>

namespace avgen::audio {

// Threading model
// ---------------
// The sample ring is an SPSC ring; the marker queue is a second SPSC ring of fixed capacity
// (kMaxMarkers, a power of two) indexed by the monotonic counters markerHead_/markerTail_.
//
// The producer publishes a marker (release on markerHead_) BEFORE it writes the samples that
// follow the mark (release on the sample ring's head). The consumer therefore snapshots the
// sample ring first (acquire) and the marker queue second (acquire): any marker whose position
// lies inside the snapshot of readable samples was published before those samples became
// visible, so it is guaranteed to be seen. Reading in the other order could let the consumer
// pull samples across a marker it has not observed yet.
//
// A marker is published only with a sample to go with it (ADR-3522): a mark waits in the producer until the next write
// that fits. So seeks while nothing plays take one place in the queue, not one each, and a full queue always has
// samples the consumer can read to empty it. While there is no room for the marker nothing is written: a sample with
// the wrong frame is worse than none.
//
// If a marker's ringPosition is behind readTotal() (only possible after drain()), the implied
// frame index of the next sample is frameIndex + (readTotal() - ringPosition), since the samples
// after a mark are contiguous in the source.

AnalysisStream::AnalysisStream(std::size_t sampleCapacity)
    : ring_(sampleCapacity) {}

void AnalysisStream::markDiscontinuity(std::uint64_t frameIndex) {
    nextFrame_ = frameIndex;
    markerOwed_ = true;
}

bool AnalysisStream::publishMarker(std::uint64_t frameIndex) {
    const std::size_t head = markerHead_.load(std::memory_order_relaxed);
    const std::size_t tail = markerTail_.load(std::memory_order_acquire);
    if (head - tail >= kMaxMarkers) {
        return false; // the consumer is far behind: kMaxMarkers runs of samples wait for it
    }
    markers_[head % kMaxMarkers] = Marker{ring_.writtenTotal(), frameIndex};
    markerHead_.store(head + 1, std::memory_order_release);
    return true;
}

std::size_t AnalysisStream::write(std::span<const float> samples) {
    if (samples.empty()) {
        return 0;
    }
    if (markerOwed_ && (ring_.freeSpace() == 0 || !publishMarker(nextFrame_))) {
        return 0;
    }
    markerOwed_ = false;
    const std::size_t written = ring_.write(samples);
    nextFrame_ += written;
    return written;
}

void AnalysisStream::writeOrDrop(std::span<const float> samples) {
    if (const std::size_t dropped = samples.size() - write(samples); dropped > 0) {
        markDiscontinuity(nextFrame_ + dropped);
    }
}

AnalysisStream::ReadResult AnalysisStream::read(std::span<float> out) {
    ReadResult result;

    // Snapshot the samples first, then the markers (see the ordering note above).
    const std::size_t readable = ring_.available();
    if (readable == 0 || out.empty()) {
        // Markers are consumed only together with samples, so a discontinuity is never reported
        // on an empty read and can never be lost by a consumer that ignores empty results.
        return result;
    }
    const std::size_t readPos = ring_.readTotal();
    std::size_t tail = markerTail_.load(std::memory_order_relaxed);
    const std::size_t head = markerHead_.load(std::memory_order_acquire);

    // Pop every marker at or behind the read position; the most recent one wins.
    while (tail != head) {
        const Marker& marker = markers_[tail % kMaxMarkers];
        if (marker.ringPosition > readPos) {
            break;
        }
        result.discontinuity = true;
        result.startFrame = marker.frameIndex + (readPos - marker.ringPosition);
        ++tail;
    }
    if (tail != markerTail_.load(std::memory_order_relaxed)) {
        markerTail_.store(tail, std::memory_order_release);
    }

    // Never read across the next marker (which now lies strictly ahead, so limit >= 1).
    std::size_t limit = std::min(out.size(), readable);
    if (tail != head) {
        const std::size_t untilMarker = markers_[tail % kMaxMarkers].ringPosition - readPos;
        limit = std::min(limit, untilMarker);
    }
    result.count = ring_.read(out.first(limit));
    return result;
}

void AnalysisStream::drain() {
    // Consumer side only. Discard buffered samples and every marker that refers to a discarded
    // position, except the most recent such marker: it stays queued (behind the read position)
    // so the next read() still reports a discontinuity with the correct implied frame index for
    // whatever the producer writes next. Markers at or past the new read position are pending
    // and untouched.
    ring_.drain();
    const std::size_t readPos = ring_.readTotal();
    std::size_t tail = markerTail_.load(std::memory_order_relaxed);
    const std::size_t head = markerHead_.load(std::memory_order_acquire);
    while (tail != head && tail + 1 != head && markers_[(tail + 1) % kMaxMarkers].ringPosition <= readPos) {
        ++tail;
    }
    if (tail != markerTail_.load(std::memory_order_relaxed)) {
        markerTail_.store(tail, std::memory_order_release);
    }
}

} // namespace avgen::audio
