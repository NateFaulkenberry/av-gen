// Native video reading: AVFoundation's AVAssetReader (see video_reader.hpp). Frames come out as 32BGRA pixel buffers
// and are swizzled to RGBA8 on the CPU, one row at a time. Compiled with ARC (src/CMakeLists.txt).

#ifdef __APPLE__

#include "assets/video_reader.hpp"

#include <fmt/format.h>

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include <algorithm>
#include <cmath>
#include <system_error>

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

class NativeReader final : public VideoReader {
public:
    explicit NativeReader(std::filesystem::path file) : file_(std::move(file)) {}

    ~NativeReader() override { stop(); }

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
            while (CMSampleBufferRef sample = [out copyNextSampleBuffer]) {
                if (CMSampleBufferGetNumSamples(sample) > 0) {
                    ++info_.frames;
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

    Result<std::optional<VideoFrame>> readNext() override {
        @autoreleasepool {
            if (reader_ == nil) {
                if (auto r = restart(next_); !r) {
                    return std::unexpected(r.error());
                }
            }
            for (;;) {
                CMSampleBufferRef sample = [output_ copyNextSampleBuffer];
                if (sample == nullptr) {
                    if (reader_.status == AVAssetReaderStatusFailed) {
                        const std::string why = errorText(reader_.error);
                        stop();
                        return fail("video: reading '{}' failed: {}", file_.string(), why);
                    }
                    return std::optional<VideoFrame>{};
                }
                CVImageBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
                if (pixels == nullptr || CMSampleBufferGetNumSamples(sample) == 0) {
                    CFRelease(sample);
                    continue;
                }
                const double seconds = CMTimeGetSeconds(CMTimeSubtract(CMSampleBufferGetPresentationTimeStamp(sample), start_));
                const auto index = static_cast<std::uint64_t>(std::max<long long>(0, std::llround(seconds * info_.fps - 0.25)));
                if (index < next_) { // before the wanted frame (the reader starts at a keyframe), or a duplicate time
                    CFRelease(sample);
                    continue;
                }
                VideoFrame frame;
                frame.index = index;
                const bool ok = copyPixels(pixels, frame);
                CFRelease(sample);
                if (!ok) {
                    return fail("video: '{}' gave a frame in an unexpected pixel format", file_.string());
                }
                next_ = index + 1;
                return std::optional<VideoFrame>(std::move(frame));
            }
        }
    }

private:
    void stop() {
        if (reader_ != nil && reader_.status == AVAssetReaderStatusReading) {
            [reader_ cancelReading];
        }
        reader_ = nil;
        output_ = nil;
    }

    Result<void> restart(std::uint64_t index) {
        @autoreleasepool {
            stop();
            NSError* error = nil;
            reader_ = [[AVAssetReader alloc] initWithAsset:asset_ error:&error];
            if (reader_ == nil) {
                return fail("video: cannot read '{}': {}", file_.string(), errorText(error));
            }
            NSDictionary* settings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)};
            output_ = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track_ outputSettings:settings];
            output_.alwaysCopiesSampleData = NO;
            [reader_ addOutput:output_];
            // Half a frame early, so the wanted frame's own time is inside the range whatever the rounding.
            const double from = std::max(0.0, (static_cast<double>(index) - 0.5) / info_.fps);
            reader_.timeRange = CMTimeRangeMake(CMTimeAdd(start_, CMTimeMakeWithSeconds(from, 60000)), kCMTimePositiveInfinity);
            if (![reader_ startReading]) {
                const std::string why = errorText(reader_.error);
                stop();
                return fail("video: cannot read '{}': {}", file_.string(), why);
            }
            next_ = index;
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
        for (std::uint32_t y = 0; y < h; ++y) {
            const std::uint8_t* src = base + static_cast<std::size_t>(y) * stride;
            std::uint8_t* dst = frame.rgba.data() + static_cast<std::size_t>(y) * w * 4;
            for (std::uint32_t x = 0; x < w; ++x) {
                dst[x * 4 + 0] = src[x * 4 + 2];
                dst[x * 4 + 1] = src[x * 4 + 1];
                dst[x * 4 + 2] = src[x * 4 + 0];
                dst[x * 4 + 3] = 255;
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

} // namespace avgen::assets

#endif // __APPLE__
