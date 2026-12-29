// Footage through AVFoundation and Vision (see footage.hpp). Compiled with ARC (src/CMakeLists.txt).

#ifdef __APPLE__

#include "footage/footage.hpp"

#include "core/log.hpp"

#include <atomic>
#include <fmt/format.h>

#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>

#include <algorithm>
#include <cmath>
#include <memory>

namespace avgen::footage {

namespace {

constexpr std::int64_t kWaitSeconds = 30; // for the file's own description; a damaged one must not hold a job for ever

template <typename T> struct Release {
    void operator()(T* p) const { CFRelease(p); }
};
template <typename Ref> using Owned = std::unique_ptr<std::remove_pointer_t<Ref>, Release<std::remove_pointer_t<Ref>>>;

std::string words(NSError* e) { return e == nil ? "no reason given" : [[e localizedDescription] UTF8String]; }

struct Opened {
    AVURLAsset* asset = nil;
    AVAssetTrack* track = nil;
    CGAffineTransform turn{};
    CGSize stored{};
    Info info;
};

NSArray<AVAssetTrack*>* tracksOf(AVAsset* asset, AVMediaType type, NSError** error) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSArray<AVAssetTrack*>* tracks = nil;
    __block NSError* why = nil;
    [asset loadTracksWithMediaType:type
                 completionHandler:^(NSArray<AVAssetTrack*>* t, NSError* e) {
                   tracks = t;
                   why = e;
                   dispatch_semaphore_signal(done);
                 }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, kWaitSeconds * static_cast<std::int64_t>(NSEC_PER_SEC))) != 0) {
        [asset cancelLoading];
        return nil;
    }
    *error = why;
    return tracks;
}

std::string codecName(FourCharCode c) {
    switch (c) {
    case kCMVideoCodecType_HEVC: return "HEVC";
    case kCMVideoCodecType_DolbyVisionHEVC: return "HEVC, Dolby Vision";
    case kCMVideoCodecType_H264: return "H.264";
    case kCMVideoCodecType_AppleProRes422: return "ProRes 422";
    case kCMVideoCodecType_AppleProRes422HQ: return "ProRes 422 HQ";
    case kCMVideoCodecType_AppleProRes4444: return "ProRes 4444";
    default: break;
    }
    std::string s;
    for (int i = 3; i >= 0; --i) {
        const char ch = static_cast<char>((c >> (8 * i)) & 0xFF);
        s += ch >= 0x20 && ch < 0x7F ? ch : '?';
    }
    return s;
}

Result<Opened> open(const std::filesystem::path& file) {
    Opened o;
    NSString* path = [NSString stringWithUTF8String:file.c_str()];
    if (path == nil) {
        return fail("the file's name cannot be read");
    }
    o.asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:@{AVURLAssetPreferPreciseDurationAndTimingKey : @YES}];
    NSError* error = nil;
    NSArray<AVAssetTrack*>* tracks = tracksOf(o.asset, AVMediaTypeVideo, &error);
    if (tracks == nil || tracks.count == 0) {
        return fail("'{}' cannot be read as a video: {}", file.filename().string(),
                    error != nil ? words(error) : tracks == nil ? std::string("it did not answer") : std::string("there are no pictures in it"));
    }
    o.track = tracks.firstObject;
    o.stored = o.track.naturalSize;
    o.turn = o.track.preferredTransform;
    Info& i = o.info;
    i.seconds = CMTimeGetSeconds(o.track.timeRange.duration);
    i.fps = static_cast<double>(o.track.nominalFrameRate);
    const double w = std::abs(o.stored.width);
    const double h = std::abs(o.stored.height);
    if (!(w >= 16 && h >= 16) || w > kMostSide || h > kMostSide) {
        return fail("'{}' has pictures of {:.0f} x {:.0f}; this reads 16 to {} a side", file.filename().string(), w, h, kMostSide);
    }
    if (!std::isfinite(i.seconds) || i.seconds <= 0.0 || i.seconds > kLongestSeconds) {
        return fail("'{}' has no usable length, or is over {:.0f} hours", file.filename().string(), kLongestSeconds / 3600.0);
    }
    if (!std::isfinite(i.fps) || i.fps <= 0.0 || i.fps > kFastestRate) {
        return fail("'{}' has no usable frame rate", file.filename().string());
    }
    const double angle = std::atan2(o.turn.b, o.turn.a) * 180.0 / M_PI;
    i.mirrored = o.turn.a * o.turn.d - o.turn.b * o.turn.c < 0.0;
    i.rotation = ((static_cast<int>(std::lround(angle / 90.0)) * 90) % 360 + 360) % 360;
    const bool side = i.rotation == 90 || i.rotation == 270;
    i.width = static_cast<std::uint32_t>(std::lround(side ? h : w));
    i.height = static_cast<std::uint32_t>(std::lround(side ? w : h));
    const double shortest = CMTimeGetSeconds(o.track.minFrameDuration);
    i.steady = !(std::isfinite(shortest) && shortest > 0.0) || shortest * i.fps > 0.9;
    for (id d in o.track.formatDescriptions) {
        const auto desc = (__bridge CMFormatDescriptionRef)d;
        i.codec = codecName(CMFormatDescriptionGetMediaSubType(desc));
        const auto curve = static_cast<CFStringRef>(CMFormatDescriptionGetExtension(desc, kCMFormatDescriptionExtension_TransferFunction));
        i.hdr = curve != nullptr && (CFEqual(curve, kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG) ||
                                     CFEqual(curve, kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ));
        break;
    }
    NSError* unused = nil;
    i.hasAudio = tracksOf(o.asset, AVMediaTypeAudio, &unused).count > 0;
    return o;
}

struct Size {
    std::uint32_t w = 0, h = 0;
};
// `side` on the longer side at most, never enlarged, even numbers (an encoder wants them).
Size fitted(std::uint32_t w, std::uint32_t h, std::uint32_t side) {
    const double k = std::min(1.0, static_cast<double>(side) / std::max(w, h));
    const auto even = [](double v) { return std::max<std::uint32_t>(2, static_cast<std::uint32_t>(std::lround(v / 2.0)) * 2); };
    return {even(w * k), even(h * k)};
}

// `image` drawn into a new picture of `size`, through `place` first.
Result<Picture> drawn(CGImageRef image, Size size, const std::function<void(CGContextRef)>& place) {
    Picture p;
    p.width = size.w;
    p.height = size.h;
    p.rgba.resize(std::size_t{size.w} * size.h * 4);
    const Owned<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
    const Owned<CGContextRef> c(CGBitmapContextCreate(p.rgba.data(), size.w, size.h, 8, std::size_t{size.w} * 4, space.get(),
                                                      static_cast<std::uint32_t>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big));
    if (!c) {
        return fail("there is no memory for a picture of {} x {}", size.w, size.h);
    }
    CGContextSetInterpolationQuality(c.get(), kCGInterpolationMedium);
    place(c.get());
    CGContextDrawImage(c.get(), CGRectMake(0, 0, 1, 1), image);
    return p;
}

// The stored picture turned the way the file asks. The unit square is the stored picture; the context's origin is bottom left.
void turnUpright(CGContextRef c, Size size, const Info& info) {
    CGContextScaleCTM(c, size.w, size.h);
    CGContextTranslateCTM(c, 0.5, 0.5);
    CGContextRotateCTM(c, -info.rotation * M_PI / 180.0);
    if (info.mirrored) { // the file's own turn is taken from its first axis, so what is left is the second axis, flipped
        CGContextScaleCTM(c, 1.0, -1.0);
    }
    CGContextTranslateCTM(c, -0.5, -0.5);
}

Result<Picture> fromBuffer(CVPixelBufferRef buffer, Size size, const Info& info) {
    if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return fail("a picture could not be read");
    }
    Result<Picture> out = fail("a picture could not be read");
    {
        const std::size_t w = CVPixelBufferGetWidth(buffer);
        const std::size_t h = CVPixelBufferGetHeight(buffer);
        const std::size_t row = CVPixelBufferGetBytesPerRow(buffer);
        const Owned<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        const Owned<CGDataProviderRef> bytes(CGDataProviderCreateWithData(nullptr, CVPixelBufferGetBaseAddress(buffer), row * h, nullptr));
        const Owned<CGImageRef> image(bytes ? CGImageCreate(w, h, 8, 32, row, space.get(),
                                                            static_cast<std::uint32_t>(kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little,
                                                            bytes.get(), nullptr, false, kCGRenderingIntentDefault)
                                            : nullptr);
        if (image) {
            out = drawn(image.get(), size, [&](CGContextRef c) { turnUpright(c, size, info); });
        }
    }
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    return out;
}

} // namespace

Result<Info> inspect(const std::filesystem::path& file) {
    @autoreleasepool {
        auto o = open(file);
        if (!o) {
            return std::unexpected(o.error());
        }
        return o->info;
    }
}

Result<std::vector<Picture>> stills(const std::filesystem::path& file, const std::vector<double>& times, std::uint32_t side) {
    @autoreleasepool {
        auto o = open(file);
        if (!o) {
            return std::unexpected(o.error());
        }
        AVAssetImageGenerator* g = [AVAssetImageGenerator assetImageGeneratorWithAsset:o->asset];
        g.appliesPreferredTrackTransform = YES;
        g.maximumSize = CGSizeMake(side, side);
        // Exact to a tenth of a second: closer than anyone reads off a sheet, and much less to decode in a long file.
        g.requestedTimeToleranceBefore = CMTimeMake(1, 10);
        g.requestedTimeToleranceAfter = CMTimeMake(1, 10);
        std::vector<Picture> out;
        for (const double t : times) {
            @autoreleasepool {
                CMTime at{};
                NSError* error = nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations" // this runs on a worker thread and wants the answer there
                const Owned<CGImageRef> image([g copyCGImageAtTime:CMTimeMakeWithSeconds(std::clamp(t, 0.0, o->info.seconds), 600) actualTime:&at error:&error]);
#pragma clang diagnostic pop
                if (!image) {
                    if (!out.empty()) {
                        continue; // the last moment of a file often has no picture
                    }
                    return fail("no picture at {:.2f} s of '{}': {}", t, file.filename().string(), words(error));
                }
                const Size size = fitted(o->info.width, o->info.height, side);
                auto p = drawn(image.get(), size, [&](CGContextRef c) { CGContextScaleCTM(c, size.w, size.h); });
                if (!p) {
                    return std::unexpected(p.error());
                }
                p->seconds = CMTimeGetSeconds(at);
                out.push_back(std::move(*p));
            }
        }
        return out;
    }
}

namespace {
std::string errorWithNumbers(NSError* error) {
    std::string out = words(error) + " [";
    for (NSError* e = error; e != nil; e = e.userInfo[NSUnderlyingErrorKey]) {
        out += fmt::format("{}{} {}", e == error ? "" : "; ", e.domain.UTF8String, static_cast<long>(e.code));
    }
    return out + "]";
}
} // namespace

Result<std::size_t> read(const std::filesystem::path& file, double from, double to, double fps, std::uint32_t side,
                         const std::function<bool(std::size_t, const Picture&)>& each) {
    @autoreleasepool {
        auto o = open(file);
        if (!o) {
            return std::unexpected(o.error());
        }
        from = std::clamp(from, 0.0, o->info.seconds);
        to = std::clamp(to, from, o->info.seconds);
        const auto count = fps > 0.0 ? static_cast<std::size_t>(std::floor((to - from) * fps + 1e-6)) : 0;
        if (count == 0) {
            return fail("there is nothing between {:.2f} and {:.2f} s", from, to);
        }
        std::vector<double> times(count);
        for (std::size_t k = 0; k < count; ++k) {
            times[k] = from + static_cast<double>(k) / fps;
        }
        return readAt(file, times, side, each);
    }
}

namespace {
std::atomic<int> gFailReaders{0};
std::atomic<std::size_t> gFailAfter{0};
} // namespace

void failReadersForTest(std::size_t afterSamples, int times) {
    gFailAfter.store(afterSamples);
    gFailReaders.store(times);
}

Result<std::size_t> readAt(const std::filesystem::path& file, const std::vector<double>& times, std::uint32_t side,
                           const std::function<bool(std::size_t, const Picture&)>& each) {
    @autoreleasepool {
        auto o = open(file);
        if (!o) {
            return std::unexpected(o.error());
        }
        const std::size_t count = times.size();
        if (count == 0 || !std::ranges::is_sorted(times) || !std::isfinite(times.front()) || !std::isfinite(times.back())) {
            return fail("there are no times to read, or they go back");
        }
        const double from = std::clamp(times.front(), 0.0, o->info.seconds);
        const double to = std::clamp(times.back(), from, o->info.seconds);
        const Size size = fitted(o->info.width, o->info.height, side);
        std::size_t next = 0;
        const auto due = [&](std::size_t k) { return std::clamp(times[k], 0.0, o->info.seconds); };
        std::optional<Error> problem;
        bool stopped = false;
        // ADR-3381: a decoder can fail part way through a sound file (it runs outside this process and can be lost). A new
        // reader then goes on from the first picture not yet handed over. One that keeps failing without getting further
        // is given up on.
        std::string why;       // the last failure's
        double failedAt = 0.0;
        int stuck = 0;         // failures in a row with no further picture
        while (next < count && !stopped && !problem) {
            const std::size_t had = next;
            const double start = due(next);
            NSError* error = nil;
            AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:o->asset error:&error];
            if (reader == nil) {
                return fail("'{}' cannot be read: {}", file.filename().string(), errorWithNumbers(error));
            }
            AVAssetReaderTrackOutput* output = [AVAssetReaderTrackOutput
                assetReaderTrackOutputWithTrack:o->track
                                 outputSettings:@{
                                     (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                                     AVVideoColorPropertiesKey : @{
                                         AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                                         AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                                         AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2
                                     }
                                 }];
            output.alwaysCopiesSampleData = NO;
            if (![reader canAddOutput:output]) {
                return fail("'{}' cannot be decoded on this Mac", file.filename().string());
            }
            [reader addOutput:output];
            const double lead = std::max(0.0, start - 1.0); // what is on screen at `start` may have started before it
            reader.timeRange = CMTimeRangeMake(CMTimeMakeWithSeconds(lead, 60000), CMTimeMakeWithSeconds(to - lead + 0.1, 60000));
            const bool started = [reader startReading];
            CMSampleBufferRef held = nullptr; // what is on screen now
            double heldAt = start;
            const auto show = [&](double until) { // every picture due before `until` is the held one
                std::optional<Picture> p;
                while (next < count && due(next) < until - 1e-6 && !stopped && !problem) {
                    if (!p) {
                        CVImageBufferRef buffer = CMSampleBufferGetImageBuffer(held);
                        auto made = buffer == nullptr ? Result<Picture>(fail("a picture at {:.2f} s is empty", heldAt)) : fromBuffer(buffer, size, o->info);
                        if (!made) {
                            problem = made.error();
                            return;
                        }
                        p = std::move(*made);
                    }
                    p->seconds = due(next);
                    stopped = !each(next, *p);
                    ++next;
                }
            };
            const bool toFail = gFailReaders.load() > 0 && gFailReaders.fetch_sub(1) > 0;
            std::size_t samples = 0;
            bool failed = false; // by the test hook
            while (started && next < count && !stopped && !problem) {
                @autoreleasepool {
                    if (toFail && samples++ >= gFailAfter.load()) {
                        failed = true;
                        break;
                    }
                    CMSampleBufferRef sample = [output copyNextSampleBuffer];
                    if (sample == nullptr) {
                        break;
                    }
                    if (CMSampleBufferGetImageBuffer(sample) == nullptr) {
                        CFRelease(sample);
                        continue;
                    }
                    const double at = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
                    if (held != nullptr) {
                        show(at);
                        CFRelease(held);
                    } // else nothing was on screen yet: the first picture stands for the start
                    held = sample;
                    heldAt = at;
                }
            }
            const bool broken = !started || failed || reader.status == AVAssetReaderStatusFailed;
            if (broken) {
                why = failed ? std::string("Cannot Decode (test)") : errorWithNumbers(reader.error);
                failedAt = heldAt;
            }
            if (held != nullptr) {
                if (!broken) {
                    show(to + 1.0); // the last picture stays until the end
                }
                CFRelease(held);
            }
            [reader cancelReading];
            if (!broken || next >= count || stopped || problem) {
                break;
            }
            stuck = next > had ? 0 : stuck + 1;
            if (stuck >= 3) {
                return fail("'{}' cannot be decoded at about {:.1f} s: {}", file.filename().string(), failedAt, why);
            }
            log::warn("video '{}': the decoder failed at about {:.1f} s ({}); reading on from {:.1f} s", file.filename().string(), failedAt, why, due(next));
            [NSThread sleepForTimeInterval:0.2 * stuck];
        }
        if (problem) {
            return std::unexpected(*problem);
        }
        if (next == 0) {
            return fail("there are no pictures between {:.2f} and {:.2f} s of '{}'", from, to, file.filename().string());
        }
        return next;
    }
}

Result<void> sideBySide(const std::filesystem::path& mp4, const std::filesystem::path& left, const std::vector<double>& leftAt,
                        const std::filesystem::path& right, const std::vector<double>& rightAt, double fps, std::uint32_t height,
                        const std::function<bool(double)>& step) {
    @autoreleasepool {
        const auto a = open(left);
        const auto b = a ? open(right) : a;
        if (!a || !b) {
            return std::unexpected(!a ? a.error() : b.error());
        }
        const std::size_t count = leftAt.size();
        if (count == 0 || rightAt.size() != count || !(fps > 0.0) || fps > 120.0 || height < 64 || height > 2160 || height % 2 != 0) {
            return fail("there is nothing to put side by side");
        }
        constexpr std::uint32_t kGap = 8;
        const auto shown = [&](const Info& i) { // as high as the film, but a very wide picture is no wider than twice that
            const double shape = static_cast<double>(i.width) / i.height;
            const auto even = [](double v) { return std::max<std::uint32_t>(2, static_cast<std::uint32_t>(std::lround(v / 2.0)) * 2); };
            const double w = height * std::min(2.0, shape);
            return Size{even(w), even(w / shape)};
        };
        const Size l = shown(a->info);
        const Size r = shown(b->info);
        const std::uint32_t width = l.w + r.w + kGap;
        std::error_code ec;
        std::filesystem::remove(mp4, ec);
        NSError* error = nil;
        AVAssetWriter* writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:mp4.c_str()]] fileType:AVFileTypeMPEG4 error:&error];
        if (writer == nil) {
            return fail("'{}' cannot be written: {}", mp4.filename().string(), words(error));
        }
        AVAssetWriterInput* input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
                                                                       outputSettings:@{
                                                                           AVVideoCodecKey : AVVideoCodecTypeH264,
                                                                           AVVideoWidthKey : @(width),
                                                                           AVVideoHeightKey : @(height),
                                                                           AVVideoColorPropertiesKey : @{
                                                                               AVVideoColorPrimariesKey : AVVideoColorPrimaries_ITU_R_709_2,
                                                                               AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
                                                                               AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2
                                                                           }
                                                                       }];
        input.expectsMediaDataInRealTime = NO;
        AVAssetWriterInputPixelBufferAdaptor* into = [AVAssetWriterInputPixelBufferAdaptor
            assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                       sourcePixelBufferAttributes:@{
                                           (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
                                           (__bridge NSString*)kCVPixelBufferWidthKey : @(width),
                                           (__bridge NSString*)kCVPixelBufferHeightKey : @(height)
                                       }];
        [writer addInput:input];
        const auto drop = [&] {
            [writer cancelWriting];
            std::filesystem::remove(mp4, ec);
        };
        if (![writer startWriting]) {
            const std::string why = words(writer.error);
            drop();
            return fail("'{}' cannot be written: {}", mp4.filename().string(), why);
        }
        [writer startSessionAtSourceTime:kCMTimeZero];
        const auto fpsTicks = static_cast<std::int64_t>(std::lround(60000.0 / fps));
        // A second at a time: the pictures of one film are held while the other's are read.
        const auto some = static_cast<std::size_t>(std::max(1.0, std::ceil(fps)));
        const Owned<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        std::optional<Error> problem;
        for (std::size_t first = 0; first < count && !problem; first += some) {
            @autoreleasepool {
                const std::size_t last = std::min(count, first + some);
                const auto part = [&](const std::vector<double>& at) { return std::vector<double>(at.begin() + static_cast<std::ptrdiff_t>(first), at.begin() + static_cast<std::ptrdiff_t>(last)); };
                std::vector<Picture> held;
                const auto readLeft = readAt(left, part(leftAt), std::max(l.w, l.h), [&](std::size_t, const Picture& p) {
                    held.push_back(p);
                    return true;
                });
                if (!readLeft) {
                    problem = readLeft.error();
                    break;
                }
                const auto readRight = readAt(right, part(rightAt), std::max(r.w, r.h), [&](std::size_t k, const Picture& p) {
                    if (!step(static_cast<double>(first + k) / static_cast<double>(count))) {
                        problem = Error{"it was stopped"};
                        return false;
                    }
                    for (int waited = 0; !input.readyForMoreMediaData; ++waited) {
                        if (writer.status != AVAssetWriterStatusWriting || waited > 30000) {
                            problem = Error{fmt::format("'{}' cannot be written: {}", mp4.filename().string(), words(writer.error))};
                            return false;
                        }
                        [NSThread sleepForTimeInterval:0.002];
                    }
                    CVPixelBufferRef raw = nullptr;
                    if (into.pixelBufferPool == nil || CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, into.pixelBufferPool, &raw) != kCVReturnSuccess) {
                        problem = Error{"there is no memory for the side-by-side film"};
                        return false;
                    }
                    const Owned<CVPixelBufferRef> buffer(raw);
                    CVPixelBufferLockBaseAddress(raw, 0);
                    {
                        const Owned<CGContextRef> c(CGBitmapContextCreate(CVPixelBufferGetBaseAddress(raw), width, height, 8, CVPixelBufferGetBytesPerRow(raw), space.get(),
                                                                          static_cast<std::uint32_t>(kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little));
                        if (c) {
                            CGContextSetRGBFillColor(c.get(), 0.0, 0.0, 0.0, 1.0);
                            CGContextFillRect(c.get(), CGRectMake(0, 0, width, height));
                            const auto put = [&](const Picture& q, Size size, double x) {
                                const Owned<CGDataProviderRef> bytes(CGDataProviderCreateWithData(nullptr, q.rgba.data(), q.rgba.size(), nullptr));
                                const Owned<CGImageRef> image(CGImageCreate(q.width, q.height, 8, 32, std::size_t{q.width} * 4, space.get(),
                                                                            static_cast<std::uint32_t>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big, bytes.get(), nullptr,
                                                                            true, kCGRenderingIntentDefault));
                                CGContextDrawImage(c.get(), CGRectMake(x, (double(height) - size.h) / 2.0, size.w, size.h), image.get());
                            };
                            if (!held.empty()) { // a film that ends early keeps its last picture
                                put(held[std::min(k, held.size() - 1)], l, 0.0);
                            }
                            put(p, r, l.w + kGap);
                        }
                    }
                    CVPixelBufferUnlockBaseAddress(raw, 0);
                    if (![into appendPixelBuffer:raw withPresentationTime:CMTimeMake(static_cast<std::int64_t>(first + k) * fpsTicks, 60000)]) {
                        problem = Error{fmt::format("'{}' cannot be written: {}", mp4.filename().string(), words(writer.error))};
                        return false;
                    }
                    return true;
                });
                if (!readRight && !problem) {
                    problem = readRight.error();
                }
            }
        }
        if (problem) {
            drop();
            return std::unexpected(*problem);
        }
        [input markAsFinished];
        [writer endSessionAtSourceTime:CMTimeMake(static_cast<std::int64_t>(count) * fpsTicks, 60000)];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [writer finishWritingWithCompletionHandler:^{
          dispatch_semaphore_signal(done);
        }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * static_cast<std::int64_t>(NSEC_PER_SEC))) != 0 || writer.status != AVAssetWriterStatusCompleted) {
            const std::string why = words(writer.error);
            drop();
            return fail("'{}' could not be finished: {}", mp4.filename().string(), why);
        }
        return {};
    }
}

Result<Sighting> findPerson(const Picture& picture, bool withJoints) {
    @autoreleasepool {
        const Owned<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        const Owned<CGDataProviderRef> bytes(CGDataProviderCreateWithData(nullptr, picture.rgba.data(), picture.rgba.size(), nullptr));
        const Owned<CGImageRef> image(bytes ? CGImageCreate(picture.width, picture.height, 8, 32, std::size_t{picture.width} * 4, space.get(),
                                                            static_cast<std::uint32_t>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big,
                                                            bytes.get(), nullptr, false, kCGRenderingIntentDefault)
                                            : nullptr);
        if (!image) {
            return fail("a picture could not be given to the person finder");
        }
        VNDetectHumanRectanglesRequest* boxes = [[VNDetectHumanRectanglesRequest alloc] init];
        boxes.upperBodyOnly = NO;
        VNDetectHumanBodyPoseRequest* pose = [[VNDetectHumanBodyPoseRequest alloc] init];
        NSArray<VNRequest*>* asked = withJoints ? @[ boxes, pose ] : @[ boxes ];
        for (VNRequest* r in asked) { // never the graphics card: the picture on the stage is its first job
            if (@available(macOS 14.0, *)) {
                NSDictionary<VNComputeStage, NSArray<id<MLComputeDeviceProtocol>>*>* stages = [r supportedComputeStageDevicesAndReturnError:nil];
                for (VNComputeStage stage in stages) {
                    for (id<MLComputeDeviceProtocol> d in stages[stage]) {
                        if (![static_cast<NSObject*>(d) isKindOfClass:[MLGPUComputeDevice class]]) {
                            [r setComputeDevice:d forComputeStage:stage];
                        }
                    }
                }
            }
        }
        VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:image.get() options:@{}];
        NSError* error = nil;
        if (![handler performRequests:asked error:&error]) {
            return fail("the Mac's person finder failed: {}", words(error));
        }
        Sighting s;
        s.seconds = picture.seconds;
        double tallest = 0.0;
        for (VNHumanObservation* q in boxes.results) {
            const CGRect b = q.boundingBox;
            if (b.size.height > tallest) {
                tallest = b.size.height;
                s.found = true;
                s.box = {b.origin.x, 1.0 - b.origin.y - b.size.height, b.size.width, b.size.height};
                s.confidence = static_cast<double>(q.confidence);
            }
        }
        for (VNHumanObservation* q in boxes.results) {
            s.people += q.boundingBox.size.height >= 0.5 * tallest ? 1 : 0;
        }
        if (withJoints && s.found) {
            NSArray<VNHumanBodyPoseObservationJointName>* names = @[
                VNHumanBodyPoseObservationJointNameNose, VNHumanBodyPoseObservationJointNameNeck, VNHumanBodyPoseObservationJointNameRoot,
                VNHumanBodyPoseObservationJointNameLeftShoulder, VNHumanBodyPoseObservationJointNameRightShoulder,
                VNHumanBodyPoseObservationJointNameLeftElbow, VNHumanBodyPoseObservationJointNameRightElbow,
                VNHumanBodyPoseObservationJointNameLeftWrist, VNHumanBodyPoseObservationJointNameRightWrist,
                VNHumanBodyPoseObservationJointNameLeftHip, VNHumanBodyPoseObservationJointNameRightHip,
                VNHumanBodyPoseObservationJointNameLeftKnee, VNHumanBodyPoseObservationJointNameRightKnee,
                VNHumanBodyPoseObservationJointNameLeftAnkle, VNHumanBodyPoseObservationJointNameRightAnkle
            ];
            double best = -1.0;
            for (VNHumanBodyPoseObservation* q in pose.results) { // the body that lies in the box
                std::array<Joint, kParts> joints{};
                double in = 0.0;
                for (std::size_t i = 0; i < kParts; ++i) {
                    VNRecognizedPoint* p = [q recognizedPointForJointName:names[i] error:nil];
                    if (p == nil) {
                        continue;
                    }
                    joints[i] = {p.location.x, 1.0 - p.location.y, static_cast<double>(p.confidence)};
                    if (joints[i].x >= s.box.x && joints[i].x <= s.box.x + s.box.w && joints[i].y >= s.box.y && joints[i].y <= s.box.y + s.box.h) {
                        in += static_cast<double>(p.confidence);
                    }
                }
                if (in > best) {
                    best = in;
                    s.joints = joints;
                }
            }
        }
        return s;
    }
}

Result<void> writeSheet(const std::filesystem::path& png, const std::vector<SheetCell>& cells, std::uint32_t columns, std::uint32_t cellWidth) {
    @autoreleasepool {
        std::uint32_t cellHeight = 0;
        for (const SheetCell& c : cells) {
            if (c.picture != nullptr && c.picture->width > 0) {
                cellHeight = std::max(cellHeight, static_cast<std::uint32_t>(std::lround(double(cellWidth) * c.picture->height / c.picture->width)));
            }
        }
        if (cells.empty() || columns == 0 || cellHeight == 0) {
            return fail("there is nothing to put on a sheet");
        }
        constexpr std::uint32_t kGap = 6;
        constexpr std::uint32_t kLabel = 22;
        const auto rows = static_cast<std::uint32_t>((cells.size() + columns - 1) / columns);
        const std::uint32_t w = columns * (cellWidth + kGap) + kGap;
        const std::uint32_t h = rows * (cellHeight + kLabel + kGap) + kGap;
        if (w > 16384 || h > 16384) {
            return fail("the sheet would be {} x {}", w, h);
        }
        const Owned<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
        const Owned<CGContextRef> c(CGBitmapContextCreate(nullptr, w, h, 8, 0, space.get(), static_cast<std::uint32_t>(kCGImageAlphaNoneSkipLast)));
        if (!c) {
            return fail("there is no memory for the sheet");
        }
        CGContextSetRGBFillColor(c.get(), 0.09, 0.09, 0.1, 1.0);
        CGContextFillRect(c.get(), CGRectMake(0, 0, w, h));
        const Owned<CTFontRef> font(CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 14.0, nullptr));
        const Owned<CGColorRef> white(CGColorCreateSRGB(0.95, 0.95, 0.95, 1.0));
        for (std::size_t i = 0; i < cells.size(); ++i) {
            const double x = kGap + static_cast<double>(i % columns) * (cellWidth + kGap);
            const double top = kGap + static_cast<double>(i / columns) * (cellHeight + kLabel + kGap);
            if (const Picture* p = cells[i].picture; p != nullptr && p->width > 0) {
                const Owned<CGDataProviderRef> bytes(CGDataProviderCreateWithData(nullptr, p->rgba.data(), p->rgba.size(), nullptr));
                const Owned<CGImageRef> image(CGImageCreate(p->width, p->height, 8, 32, std::size_t{p->width} * 4, space.get(),
                                                            static_cast<std::uint32_t>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big,
                                                            bytes.get(), nullptr, true, kCGRenderingIntentDefault));
                const double ph = double(cellWidth) * p->height / p->width;
                CGContextDrawImage(c.get(), CGRectMake(x, h - top - ph, cellWidth, ph), image.get());
            }
            NSString* label = [NSString stringWithUTF8String:cells[i].label.c_str()];
            if (label.length > 0) {
                NSAttributedString* t = [[NSAttributedString alloc]
                    initWithString:label
                        attributes:@{(__bridge id)kCTFontAttributeName : (__bridge id)font.get(), (__bridge id)kCTForegroundColorAttributeName : (__bridge id)white.get()}];
                const Owned<CTLineRef> line(CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)t));
                CGContextSetTextPosition(c.get(), x + 2, h - top - cellHeight - kLabel + 6);
                CTLineDraw(line.get(), c.get());
            }
        }
        const Owned<CGImageRef> sheet(CGBitmapContextCreateImage(c.get()));
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:png.c_str()]];
        const Owned<CGImageDestinationRef> to(CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, nullptr));
        if (!sheet || !to) {
            return fail("the sheet could not be written to '{}'", png.filename().string());
        }
        CGImageDestinationAddImage(to.get(), sheet.get(), nullptr);
        if (!CGImageDestinationFinalize(to.get())) {
            return fail("the sheet could not be written to '{}'", png.filename().string());
        }
        return {};
    }
}

} // namespace avgen::footage

#endif
