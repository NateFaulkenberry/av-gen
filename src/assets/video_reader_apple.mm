// Native video reading (see video_reader.hpp): AVAssetReader hands out the compressed samples (a pass-through read, no
// decoding of its own) and a VideoToolbox decompression session decodes them on the reader's thread, marked real-time so
// a loaded machine does not starve it, into 32BGRA pixel buffers swizzled to RGBA8 into the caller's frame. Samples come
// in decode order; frames go out in presentation order through a short reorder queue. Decoding our own samples is what
// lets a reader that is behind skip the frames no other frame refers to (most B-frames) without decoding them.
// Compiled with ARC (src/CMakeLists.txt).

#ifdef __APPLE__

#include "assets/video_reader.hpp"

#include <fmt/format.h>

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <system_error>
#include <vector>

namespace avgen::assets {

namespace {

std::string errorText(NSError* error) {
    if (error == nil) {
        return "unknown error";
    }
    return [[error localizedDescription] UTF8String];
}

NSURL* fileUrl(const std::filesystem::path& path) {
    return [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
}

NSArray<AVAssetTrack*>* loadTracks(AVAsset* asset, AVMediaType mediaType, NSError** outError) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSArray<AVAssetTrack*>* result = nil;
    __block NSError* loadError = nil;
    [asset loadTracksWithMediaType:mediaType
                 completionHandler:^(NSArray<AVAssetTrack*>* tracks, NSError* error) {
                   result = tracks;
                   loadError = error;
                   dispatch_semaphore_signal(done);
                 }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (outError != nullptr) {
        *outError = loadError;
    }
    return result;
}

// A sample's first attachment `key` (nullptr when it has none).
const void* attachment(CMSampleBufferRef sample, CFStringRef key) {
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments == nullptr || CFArrayGetCount(attachments) == 0) {
        return nullptr;
    }
    return CFDictionaryGetValue(static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0)), key);
}

// A sample that starts a group of pictures (no NotSync attachment, or one that says false).
bool isSync(CMSampleBufferRef sample) {
    const void* notSync = attachment(sample, kCMSampleAttachmentKey_NotSync);
    return notSync == nullptr || notSync == kCFBooleanFalse;
}

// A sample no other sample refers to (a B-frame, usually): skipping it costs no other frame.
bool isDisposable(CMSampleBufferRef sample) {
    return attachment(sample, kCMSampleAttachmentKey_IsDependedOnByOthers) == kCFBooleanFalse;
}

class NativeReader final : public VideoReader {
public:
    explicit NativeReader(std::filesystem::path file) : file_(std::move(file)) {}

    ~NativeReader() override {
        stop();
        if (session_ != nullptr) {
            VTDecompressionSessionInvalidate(session_);
            CFRelease(session_);
        }
        if (format_ != nullptr) {
            CFRelease(format_);
        }
    }

    Result<void> open() {
        @autoreleasepool {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file_, ec)) {
                return fail("video: '{}' does not exist", file_.string());
            }
            asset_ = [AVURLAsset URLAssetWithURL:fileUrl(file_)
                                         options:@{AVURLAssetPreferPreciseDurationAndTimingKey : @YES}];
            NSError* error = nil;
            NSArray<AVAssetTrack*>* video = loadTracks(asset_, AVMediaTypeVideo, &error);
            if (video == nil || video.count == 0) {
                return fail("video: '{}' has no video track{}", file_.string(),
                            error != nil ? ": " + errorText(error) : std::string());
            }
            NSArray<AVAssetTrack*>* audio = loadTracks(asset_, AVMediaTypeAudio, nullptr);
            track_ = video[0];
            const CGSize size = track_.naturalSize;
            info_.width = static_cast<std::uint32_t>(std::llround(size.width));
            info_.height = static_cast<std::uint32_t>(std::llround(size.height));
            info_.durationSeconds = CMTimeGetSeconds(track_.timeRange.duration);
            info_.hasAudio = audio != nil && audio.count > 0;
            start_ = track_.timeRange.start;
            // The exact frame count: a pass-through read of the samples (no decoding).
            AVAssetReader* counter = [[AVAssetReader alloc] initWithAsset:asset_ error:&error];
            if (counter == nil) {
                return fail("video: cannot read '{}': {}", file_.string(), errorText(error));
            }
            AVAssetReaderTrackOutput* out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_
                                                                                        outputSettings:nil];
            [counter addOutput:out];
            if (![counter startReading]) {
                return fail("video: cannot read '{}': {}", file_.string(), errorText(counter.error));
            }
            // The keyframes' times too: a sample whose attachments do not say NotSync starts a group of pictures. A
            // pass-through read gives the samples' own times, which with B-frames start a few frames after the track's
            // presentation start (the edit list that hides the reorder delay is not applied): they count from the
            // earliest sample time, which is frame 0.
            std::vector<double> keyTimes;
            double earliest = std::numeric_limits<double>::infinity();
            while (CMSampleBufferRef sample = [out copyNextSampleBuffer]) {
                if (CMSampleBufferGetNumSamples(sample) > 0) {
                    ++info_.frames;
                    earliest = std::min(earliest, CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)));
                    if (isSync(sample)) {
                        keyTimes.push_back(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)));
                    }
                }
                CFRelease(sample);
            }
            if (counter.status == AVAssetReaderStatusFailed) {
                return fail("video: reading '{}' failed: {}", file_.string(), errorText(counter.error));
            }
            if (info_.frames == 0 || info_.width == 0 || info_.height == 0) {
                return fail("video: '{}' has no frames", file_.string());
            }
            double fps = track_.nominalFrameRate;
            if (!(fps > 0.0) && info_.durationSeconds > 0.0) {
                fps = static_cast<double>(info_.frames) / info_.durationSeconds;
            }
            info_.fps = fps > 0.0 ? fps : 30.0;
            for (const double t : keyTimes) {
                info_.keyframes.push_back(
                    static_cast<std::uint64_t>(std::max<long long>(0, std::llround((t - earliest) * info_.fps - 0.25))));
            }
            std::sort(info_.keyframes.begin(), info_.keyframes.end());
            earliest_ = earliest;
            // The decoder: VideoToolbox, hardware where the machine has it, real-time so it keeps its priority under load.
            NSArray* formats = track_.formatDescriptions;
            if (formats.count == 0) {
                return fail("video: '{}' has no format description", file_.string());
            }
            format_ = (__bridge CMVideoFormatDescriptionRef)formats[0];
            CFRetain(format_);
            NSDictionary* destination = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)};
            const OSStatus made = VTDecompressionSessionCreate(kCFAllocatorDefault, format_, nullptr,
                                                               (__bridge CFDictionaryRef)destination, nullptr, &session_);
            if (made != noErr || session_ == nullptr) {
                return fail("video: '{}' cannot be decoded here (VideoToolbox error {})", file_.string(), made);
            }
            VTSessionSetProperty(session_, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
        }
        return {};
    }

    [[nodiscard]] const VideoStreamInfo& info() const override { return info_; }

    Result<void> seek(std::uint64_t index) override {
        index = std::min<std::uint64_t>(index, info_.frames - 1);
        if (reader_ != nil && index == next_ && reader_.status == AVAssetReaderStatusReading) {
            return {};
        }
        return restart(index);
    }

    Result<bool> readNext(VideoFrame& frame, bool dropDisposable) override {
        @autoreleasepool {
            if (reader_ == nil) {
                if (auto r = restart(next_); !r) {
                    return std::unexpected(r.error());
                }
            }
            for (;;) {
                // A decoded frame leaves once the queue is deeper than any reordering (or the file has ended).
                if (!pending_.empty() && (ended_ || pending_.size() > kReorder)) {
                    auto first = std::min_element(pending_.begin(), pending_.end(),
                                                  [](const Pending& x, const Pending& y) { return x.index < y.index; });
                    const Pending out = *first;
                    pending_.erase(first);
                    if (out.index < next_) { // before the wanted frame (decoded only as a reference)
                        CVPixelBufferRelease(out.pixels);
                        continue;
                    }
                    frame.index = out.index;
                    const bool ok = copyPixels(out.pixels, frame);
                    CVPixelBufferRelease(out.pixels);
                    if (!ok) {
                        return fail("video: '{}' gave a frame in an unexpected pixel format", file_.string());
                    }
                    next_ = out.index + 1;
                    return true;
                }
                if (ended_) {
                    return false;
                }
                CMSampleBufferRef sample = [output_ copyNextSampleBuffer];
                if (sample == nullptr) {
                    if (reader_.status == AVAssetReaderStatusFailed) {
                        const std::string why = errorText(reader_.error);
                        stop();
                        return fail("video: reading '{}' failed: {}", file_.string(), why);
                    }
                    VTDecompressionSessionWaitForAsynchronousFrames(session_);
                    ended_ = true;
                    continue;
                }
                if (CMSampleBufferGetNumSamples(sample) == 0) {
                    CFRelease(sample);
                    continue;
                }
                const auto index = indexOf(sample);
                if (!synced_) {
                    // Decoding starts on a keyframe at or before the wanted frame.
                    if (!isSync(sample)) {
                        CFRelease(sample);
                        continue;
                    }
                    if (index > next_ && from_ > 0) {
                        // The read began past the keyframe it needed: begin a group of pictures earlier.
                        CFRelease(sample);
                        const std::uint64_t wanted = next_;
                        if (auto r = startAt(wanted, keyframeAtOrBefore(from_ - 1)); !r) {
                            return std::unexpected(r.error());
                        }
                        continue;
                    }
                    synced_ = true;
                }
                if (isDisposable(sample) && (index < next_ || dropDisposable)) {
                    CFRelease(sample); // nothing refers to it and it will not be shown: not decoded at all
                    continue;
                }
                VTDecodeInfoFlags flags = 0;
                std::vector<Pending>* queue = &pending_;
                const OSStatus status = VTDecompressionSessionDecodeFrameWithOutputHandler(
                    session_, sample, 0, &flags,
                    ^(OSStatus decoded, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
                      if (decoded == noErr && image != nullptr) {
                          queue->push_back(Pending{index, CVPixelBufferRetain(image)});
                      }
                    });
                CFRelease(sample);
                if (status != noErr) {
                    stop();
                    return fail("video: decoding '{}' failed (VideoToolbox error {})", file_.string(), status);
                }
            }
        }
    }

private:
    struct Pending {
        std::uint64_t index = 0;
        CVPixelBufferRef pixels = nullptr;
    };
    // Frames held back for reordering: B-frames come after the frames they sit between in decode order.
    static constexpr std::size_t kReorder = 4;

    // The frame a sample shows (its time counted from the earliest sample time, which is frame 0).
    [[nodiscard]] std::uint64_t indexOf(CMSampleBufferRef sample) const {
        const double t = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)) - earliest_;
        return static_cast<std::uint64_t>(std::max<long long>(0, std::llround(t * info_.fps - 0.25)));
    }

    void stop() {
        if (reader_ != nil && reader_.status == AVAssetReaderStatusReading) {
            [reader_ cancelReading];
        }
        reader_ = nil;
        output_ = nil;
        for (const Pending& p : pending_) {
            CVPixelBufferRelease(p.pixels);
        }
        pending_.clear();
        ended_ = false;
        synced_ = false;
    }

    // The keyframe at or before frame `index`.
    [[nodiscard]] std::uint64_t keyframeAtOrBefore(std::uint64_t index) const {
        auto it = std::upper_bound(info_.keyframes.begin(), info_.keyframes.end(), index);
        return it == info_.keyframes.begin() ? 0 : *(it - 1);
    }

    Result<void> restart(std::uint64_t index) { return startAt(index, keyframeAtOrBefore(index)); }

    // Reads the compressed samples from keyframe `key` on, for frame `index`.
    Result<void> startAt(std::uint64_t index, std::uint64_t key) {
        @autoreleasepool {
            stop();
            NSError* error = nil;
            reader_ = [[AVAssetReader alloc] initWithAsset:asset_ error:&error];
            if (reader_ == nil) {
                return fail("video: cannot read '{}': {}", file_.string(), errorText(error));
            }
            output_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_ outputSettings:nil];
            output_.alwaysCopiesSampleData = NO;
            [reader_ addOutput:output_];
            // Half a frame before the keyframe, so its own time is inside the range whatever the rounding.
            const double from = std::max(0.0, (static_cast<double>(key) - 0.5) / info_.fps);
            reader_.timeRange = CMTimeRangeMake(CMTimeAdd(start_, CMTimeMakeWithSeconds(from, 60000)), kCMTimePositiveInfinity);
            if (![reader_ startReading]) {
                const std::string why = errorText(reader_.error);
                stop();
                return fail("video: cannot read '{}': {}", file_.string(), why);
            }
            next_ = index;
            from_ = key;
        }
        return {};
    }

    bool copyPixels(CVImageBufferRef pixels, VideoFrame& frame) const {
        if (CVPixelBufferGetPixelFormatType(pixels) != kCVPixelFormatType_32BGRA) {
            return false;
        }
        CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
        const auto* base = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(pixels));
        const std::size_t stride = CVPixelBufferGetBytesPerRow(pixels);
        const auto w = static_cast<std::uint32_t>(CVPixelBufferGetWidth(pixels));
        const auto h = static_cast<std::uint32_t>(CVPixelBufferGetHeight(pixels));
        frame.width = w;
        frame.height = h;
        frame.rgba.resize(static_cast<std::size_t>(w) * h * 4);
        // BGRA to RGBA a word at a time (swap bytes 0 and 2, alpha opaque), a loop the compiler vectorises.
        for (std::uint32_t y = 0; y < h; ++y) {
            const std::uint8_t* src = base + static_cast<std::size_t>(y) * stride;
            std::uint8_t* dst = frame.rgba.data() + static_cast<std::size_t>(y) * w * 4;
            for (std::uint32_t x = 0; x < w; ++x) {
                std::uint32_t v;
                std::memcpy(&v, src + x * 4, 4);
                v = (v & 0x0000FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16) | 0xFF000000u;
                std::memcpy(dst + x * 4, &v, 4);
            }
        }
        CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
        return true;
    }

    std::filesystem::path file_;
    VideoStreamInfo info_;
    AVURLAsset* asset_ = nil;
    AVAssetTrack* track_ = nil;
    AVAssetReader* reader_ = nil;
    AVAssetReaderTrackOutput* output_ = nil;
    CMTime start_ = kCMTimeZero;
    double earliest_ = 0.0;  // the earliest sample time (frame 0), in the samples' own timeline
    CMVideoFormatDescriptionRef format_ = nullptr;
    VTDecompressionSessionRef session_ = nullptr;
    std::vector<Pending> pending_;
    bool ended_ = false;     // the samples ran out: what is queued leaves in order
    bool synced_ = false;    // decoding has begun on a keyframe
    std::uint64_t from_ = 0; // the keyframe the current read began on
    std::uint64_t next_ = 0; // the index the next `readNext` returns at the least
};

} // namespace

Result<std::unique_ptr<VideoReader>> openVideoReader(const std::filesystem::path& file) {
    auto reader = std::make_unique<NativeReader>(file);
    if (auto opened = reader->open(); !opened) {
        return std::unexpected(opened.error());
    }
    return std::unique_ptr<VideoReader>(std::move(reader));
}

Result<audio::AudioFile> readClipAudio(const std::filesystem::path& file, const std::atomic<bool>& cancel) {
    @autoreleasepool {
        AVURLAsset* asset = [AVURLAsset URLAssetWithURL:fileUrl(file)
                                                options:@{AVURLAssetPreferPreciseDurationAndTimingKey : @YES}];
        NSError* error = nil;
        NSArray<AVAssetTrack*>* audioTracks = loadTracks(asset, AVMediaTypeAudio, &error);
        NSArray<AVAssetTrack*>* videoTracks = loadTracks(asset, AVMediaTypeVideo, nullptr);
        if (audioTracks == nil || audioTracks.count == 0) {
            return fail("video: '{}' has no sound track", file.string());
        }
        AVAssetTrack* track = audioTracks[0];
        const double origin = videoTracks != nil && videoTracks.count > 0
                                  ? CMTimeGetSeconds(videoTracks[0].timeRange.start)
                                  : 0.0;
        double rate = 0.0;
        std::uint32_t channels = 0;
        if (track.formatDescriptions.count > 0) {
            const auto format = (__bridge CMAudioFormatDescriptionRef)track.formatDescriptions[0];
            if (const AudioStreamBasicDescription* asbd = CMAudioFormatDescriptionGetStreamBasicDescription(format)) {
                rate = asbd->mSampleRate;
                channels = asbd->mChannelsPerFrame;
            }
        }
        if (!(rate > 0.0) || channels == 0) {
            return fail("video: the sound of '{}' has no format", file.string());
        }
        NSMutableDictionary* settings = [@{
            AVFormatIDKey : @(kAudioFormatLinearPCM),
            AVLinearPCMBitDepthKey : @32,
            AVLinearPCMIsFloatKey : @YES,
            AVLinearPCMIsBigEndianKey : @NO,
            AVLinearPCMIsNonInterleaved : @NO,
            AVSampleRateKey : @(rate),
        } mutableCopy];
        if (channels > 2) {
            channels = 2;
            AudioChannelLayout layout{};
            layout.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
            settings[AVNumberOfChannelsKey] = @2;
            settings[AVChannelLayoutKey] = [NSData dataWithBytes:&layout length:sizeof(layout)];
        }
        AVAssetReader* reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
        if (reader == nil) {
            return fail("video: cannot read '{}': {}", file.string(), errorText(error));
        }
        AVAssetReaderTrackOutput* output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                                                      outputSettings:settings];
        if (![reader canAddOutput:output]) {
            return fail("video: the sound of '{}' cannot be decoded", file.string());
        }
        [reader addOutput:output];
        if (![reader startReading]) {
            return fail("video: cannot read the sound of '{}': {}", file.string(), errorText(reader.error));
        }
        std::vector<float> samples; // interleaved
        std::vector<float> block;
        while (CMSampleBufferRef sample = [output copyNextSampleBuffer]) {
            if (cancel.load()) {
                CFRelease(sample);
                [reader cancelReading];
                return fail("video: reading the sound of '{}' was cancelled", file.string());
            }
            CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
            const std::size_t frames = static_cast<std::size_t>(CMSampleBufferGetNumSamples(sample));
            const double at = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)) - origin;
            const std::size_t bytes = frames * channels * sizeof(float);
            if (data != nullptr && frames > 0 && std::isfinite(at) && CMBlockBufferGetDataLength(data) >= bytes) {
                block.resize(frames * channels);
                if (CMBlockBufferCopyDataBytes(data, 0, bytes, block.data()) == kCMBlockBufferNoErr) {
                    // Placed by its own time: a gap (a late start) is silence; a rounding of a sample is joined up.
                    long long first = std::llround(at * rate);
                    const auto have = static_cast<long long>(samples.size() / channels);
                    if (std::llabs(first - have) <= 1) {
                        first = have;
                    }
                    const std::size_t skip = first < 0 ? std::min<std::size_t>(frames, static_cast<std::size_t>(-first)) : 0;
                    if (skip < frames) {
                        const auto start = static_cast<std::size_t>(std::max<long long>(0, first)) * channels;
                        const std::size_t count = (frames - skip) * channels;
                        if (samples.size() < start + count) {
                            samples.resize(start + count, 0.0f);
                        }
                        std::copy_n(block.begin() + static_cast<std::ptrdiff_t>(skip * channels), count,
                                    samples.begin() + static_cast<std::ptrdiff_t>(start));
                    }
                }
            }
            CFRelease(sample);
        }
        if (reader.status == AVAssetReaderStatusFailed) {
            return fail("video: reading the sound of '{}' failed: {}", file.string(), errorText(reader.error));
        }
        return audio::AudioFile::fromInterleaved(std::move(samples), channels,
                                                 static_cast<std::uint32_t>(std::llround(rate)));
    }
}

} // namespace avgen::assets

#endif // __APPLE__
