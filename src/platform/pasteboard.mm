#include "platform/pasteboard.hpp"

#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>

#include <array>
#include <utility>

namespace avgen::platform {
namespace {

std::string words(NSString* s) { return s == nil ? std::string{} : std::string(s.UTF8String); }

std::vector<std::uint8_t> bytesOf(NSData* data) {
    const auto* begin = static_cast<const std::uint8_t*>(data.bytes);
    return {begin, begin + data.length};
}

// The kinds taken, best first; the second says what the file is called ("": made a PNG first).
const std::array<std::pair<NSString*, const char*>, 6>& pictureTypes() {
    static const std::array<std::pair<NSString*, const char*>, 6> types{{{@"public.png", "png"},
                                                                        {@"public.jpeg", "jpg"},
                                                                        {@"com.compuserve.gif", "gif"},
                                                                        {@"public.tiff", ""},
                                                                        {@"public.heic", ""},
                                                                        {@"org.webmproject.webp", ""}}};
    return types;
}

class SystemPasteboard final : public Pasteboard {
public:
    PasteboardContents look() override {
        @autoreleasepool {
            NSPasteboard* pb = NSPasteboard.generalPasteboard;
            PasteboardContents out;
            NSArray<NSURL*>* urls = [pb readObjectsForClasses:@[ NSURL.class ]
                                                      options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
            for (NSURL* url in urls) {
                // Finder gives a file by reference (file:///.file/id=...): the path it stands for.
                if (NSString* path = url.filePathURL.path; path != nil) {
                    out.files.emplace_back(path.fileSystemRepresentation);
                }
            }
            out.text = words([pb stringForType:NSPasteboardTypeString]);
            out.urlName = words([pb stringForType:@"public.url-name"]);
            NSMutableArray<NSString*>* wanted = [NSMutableArray array];
            for (const auto& [type, extension] : pictureTypes()) {
                [wanted addObject:type];
            }
            out.picture = [pb availableTypeFromArray:wanted] != nil;
            return out;
        }
    }

    Result<PasteboardPicture> picture() override {
        @autoreleasepool {
            NSPasteboard* pb = NSPasteboard.generalPasteboard;
            for (const auto& [type, extension] : pictureTypes()) {
                NSData* data = [pb dataForType:type];
                if (data == nil || data.length == 0) {
                    continue;
                }
                if (extension[0] != '\0') {
                    return PasteboardPicture{bytesOf(data), extension};
                }
                auto png = pictureAsPng({static_cast<const std::uint8_t*>(data.bytes), data.length});
                if (!png) {
                    return std::unexpected(png.error());
                }
                return PasteboardPicture{std::move(*png), "png"};
            }
            return fail("the clipboard holds no picture");
        }
    }
};

} // namespace

std::unique_ptr<Pasteboard> systemPasteboard() { return std::make_unique<SystemPasteboard>(); }

Result<std::vector<std::uint8_t>> pictureAsPng(std::span<const std::uint8_t> bytes) {
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:bytes.data() length:bytes.size()];
        CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, nullptr);
        if (source == nullptr) {
            return fail("the picture could not be read");
        }
        CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
        CFRelease(source);
        if (image == nullptr) {
            return fail("the picture could not be read");
        }
        NSMutableData* out = [NSMutableData data];
        CGImageDestinationRef to =
            CGImageDestinationCreateWithData((__bridge CFMutableDataRef)out, CFSTR("public.png"), 1, nullptr);
        bool written = false;
        if (to != nullptr) {
            CGImageDestinationAddImage(to, image, nullptr);
            written = CGImageDestinationFinalize(to);
            CFRelease(to);
        }
        CGImageRelease(image);
        if (!written) {
            return fail("the picture could not be written as a PNG");
        }
        return bytesOf(out);
    }
}

} // namespace avgen::platform
