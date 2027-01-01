#include "platform/splash.hpp"

#include "ui/kit/font_data.hpp"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

// The drawing (the owner's choice, 31 Dec): a 720 x 420 card, the lettering in blocks of u = 10 on a 460 x 100 grid
// shown at 520/494, two offset outlines behind it, and 46 bars under it over the same width. All sizes are in points.
namespace avgen::platform {
namespace {

constexpr CGFloat kCardW = 720.0;
constexpr CGFloat kCardH = 420.0;
constexpr CGFloat kMargin = 120.0; // room for the shadow
constexpr CGFloat kScale = 520.0 / 494.0;
constexpr CGFloat kLogoX = 104.0; // the lettering's top left on the card
constexpr CGFloat kLogoY = 84.0;
constexpr CGFloat kUnit = 10.0;
constexpr int kColumns = 46;
constexpr CGFloat kArtW = kColumns * kUnit; // 460
constexpr CGFloat kBaseline = 214.0;        // of the bars, in the art's units
constexpr CGFloat kTallest = 54.0;
constexpr int kBars = 46;

struct Glyph {
    const char* rows[5];
};
static_assert(7 + 1 + 8 + 1 + 4 + 8 + 1 + 7 + 1 + 8 == kColumns); // "AV GEN" and its gaps
constexpr Glyph kA{{".XXXXX.", "XX...XX", "XXXXXXX", "XX...XX", "XX...XX"}};
constexpr Glyph kV{{"XX....XX", "XX....XX", "XX....XX", ".XX..XX.", "..XXXX.."}};
constexpr Glyph kG{{".XXXXXX.", "XX......", "XX..XXXX", "XX....XX", ".XXXXXX."}};
constexpr Glyph kE{{"XXXXXXX", "XX.....", "XXXXX..", "XX.....", "XXXXXXX"}};
constexpr Glyph kN{{"XXX...XX", "XXXX..XX", "XX.XX.XX", "XX..XXXX", "XX...XXX"}};

using Cells = std::array<std::array<bool, 10>, kColumns>;

Cells lettering() {
    Cells cells{};
    int x = 0;
    for (const Glyph* g : {&kA, &kV, static_cast<const Glyph*>(nullptr), &kG, &kE, &kN}) {
        if (g == nullptr) {
            x += 4; // the space
            continue;
        }
        const int width = static_cast<int>(std::string_view(g->rows[0]).size());
        for (int r = 0; r < 5; ++r) {
            for (int c = 0; c < width; ++c) {
                if (g->rows[r][c] == 'X') {
                    cells[static_cast<std::size_t>(x + c)][static_cast<std::size_t>(2 * r)] = true;
                    cells[static_cast<std::size_t>(x + c)][static_cast<std::size_t>(2 * r + 1)] = true;
                }
            }
        }
        x += width + 1;
    }
    return cells;
}

CGFloat barHeight(int i) { return kTallest * (0.25 + 0.75 * std::abs(std::sin(i * 1.7) * std::cos(i * 0.61 + 0.4))); }

// A bar's place on the card, from its top left.
CGRect barRect(int i) {
    const CGFloat step = kArtW / kBars;
    const CGFloat h = barHeight(i);
    return CGRectMake(kLogoX + (i * step + step * 0.12) * kScale, kLogoY + (kBaseline - h) * kScale, step * 0.76 * kScale,
                      h * kScale);
}

CGColorRef colour(CGFloat r, CGFloat g, CGFloat b, CGFloat a = 1.0) CF_RETURNS_RETAINED {
    return CGColorCreateSRGB(r / 255.0, g / 255.0, b / 255.0, a);
}

// The lettering's gradient, from (0,0) to (460,60) of the art, across whatever is clipped.
void fillGradient(CGContextRef ctx) {
    constexpr CGFloat stops[] = {0.0, 0.2, 0.38, 0.6, 0.82, 1.0};
    constexpr CGFloat parts[] = {0x00, 0xf0, 0xff, 255, 0x00, 0xa8, 0xff, 255, 0x6a, 0x5c, 0xff, 255,
                                 0xff, 0x5c, 0xff, 255, 0xff, 0x9a, 0xb0, 255, 0xff, 0xef, 0x80, 255};
    CGFloat unit[24];
    for (int i = 0; i < 24; ++i) {
        unit[i] = parts[i] / 255.0;
    }
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGGradientRef gradient = CGGradientCreateWithColorComponents(space, unit, stops, 6);
    CGContextDrawLinearGradient(ctx, gradient, CGPointMake(0, 0), CGPointMake(kArtW, 60),
                                kCGGradientDrawsBeforeStartLocation | kCGGradientDrawsAfterEndLocation);
    CGGradientRelease(gradient);
    CGColorSpaceRelease(space);
}

// A picture the size of the card, drawn with the origin at its top left.
CGImageRef cardPicture(CGFloat scale, const std::function<void(CGContextRef)>& draw) CF_RETURNS_RETAINED {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    const auto w = static_cast<std::size_t>(std::lround(kCardW * scale));
    const auto h = static_cast<std::size_t>(std::lround(kCardH * scale));
    CGContextRef ctx = CGBitmapContextCreate(nullptr, w, h, 8, 0, space, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    CGContextTranslateCTM(ctx, 0, static_cast<CGFloat>(h));
    CGContextScaleCTM(ctx, scale, -scale);
    draw(ctx);
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return image;
}

void drawLettering(CGContextRef ctx) {
    const Cells cells = lettering();
    const auto at = [&](int x, int y) {
        return x >= 0 && x < kColumns && y >= 0 && y < 10 && cells[static_cast<std::size_t>(x)][static_cast<std::size_t>(y)];
    };
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, kLogoX, kLogoY);
    CGContextScaleCTM(ctx, kScale, kScale);
    // The two outlines behind, together at 60 %.
    CGContextSaveGState(ctx);
    CGContextSetAlpha(ctx, 0.6);
    CGContextBeginTransparencyLayer(ctx, nullptr);
    for (const CGPoint offset : {CGPointMake(8, 12), CGPointMake(4, 6)}) {
        CGContextSaveGState(ctx);
        CGContextTranslateCTM(ctx, offset.x, offset.y);
        for (int x = 0; x < kColumns; ++x) {
            for (int y = 0; y < 10; ++y) {
                if (!at(x, y)) {
                    continue;
                }
                const CGFloat l = x * kUnit, t = y * kUnit, r = l + kUnit, b = t + kUnit;
                const auto edge = [&](CGFloat x0, CGFloat y0, CGFloat x1, CGFloat y1) {
                    CGContextMoveToPoint(ctx, x0, y0);
                    CGContextAddLineToPoint(ctx, x1, y1);
                };
                if (!at(x, y - 1)) edge(l, t, r, t);
                if (!at(x, y + 1)) edge(l, b, r, b);
                if (!at(x - 1, y)) edge(l, t, l, b);
                if (!at(x + 1, y)) edge(r, t, r, b);
            }
        }
        CGContextSetLineWidth(ctx, 1.8);
        CGContextSetLineCap(ctx, kCGLineCapSquare);
        CGContextReplacePathWithStrokedPath(ctx);
        CGContextClip(ctx);
        fillGradient(ctx);
        CGContextRestoreGState(ctx);
    }
    CGContextEndTransparencyLayer(ctx);
    CGContextRestoreGState(ctx);
    // The letters, hard-edged.
    CGContextSetShouldAntialias(ctx, false);
    for (int x = 0; x < kColumns; ++x) {
        for (int y = 0; y < 10; ++y) {
            if (at(x, y)) {
                CGContextAddRect(ctx, CGRectMake(x * kUnit, y * kUnit, kUnit, kUnit));
            }
        }
    }
    CGContextClip(ctx);
    fillGradient(ctx);
    CGContextRestoreGState(ctx);
}

void drawBars(CGContextRef ctx, bool lit) {
    CGContextSaveGState(ctx);
    if (!lit) {
        CGColorRef dim = colour(255, 255, 255, 0.10);
        CGContextSetFillColorWithColor(ctx, dim);
        for (int i = 0; i < kBars; ++i) {
            CGContextFillRect(ctx, barRect(i));
        }
        CGColorRelease(dim);
    } else {
        for (int i = 0; i < kBars; ++i) {
            CGContextAddRect(ctx, barRect(i));
        }
        CGContextClip(ctx);
        CGContextTranslateCTM(ctx, kLogoX, kLogoY);
        CGContextScaleCTM(ctx, kScale, kScale);
        fillGradient(ctx);
    }
    CGContextRestoreGState(ctx);
}

void drawWords(CGContextRef ctx, CTFontRef font, const std::string& words, const std::string& version) {
    CGColorRef grey = colour(0x96, 0x9f, 0xaf);
    NSDictionary* attributes =
        @{(id)kCTFontAttributeName : (__bridge id)font, (id)kCTForegroundColorAttributeName : (__bridge id)grey};
    CGContextSetTextMatrix(ctx, CGAffineTransformMakeScale(1, -1));
    constexpr CGFloat baseline = kCardH - 24.0 - 5.0;
    for (int side = 0; side < 2; ++side) {
        NSString* text = [NSString stringWithUTF8String:(side == 0 ? words : version).c_str()];
        CTLineRef line = CTLineCreateWithAttributedString(
            (__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:text attributes:attributes]);
        const double width = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
        CGContextSetTextPosition(ctx, side == 0 ? 32.0 : kCardW - 32.0 - width, baseline);
        CTLineDraw(line, ctx);
        CFRelease(line);
    }
    CGColorRelease(grey);
}

// A layer's frame from a rectangle given from the card's top left (AppKit counts from the bottom).
CGRect onCard(CGRect r) { return CGRectMake(r.origin.x, kCardH - CGRectGetMaxY(r), r.size.width, r.size.height); }

CALayer* pictureLayer(CGImageRef image, CGFloat scale) {
    CALayer* layer = [CALayer layer];
    layer.frame = CGRectMake(0, 0, kCardW, kCardH);
    layer.contentsScale = scale;
    layer.contents = (__bridge id)image;
    CGImageRelease(image);
    return layer;
}

} // namespace

void setClickThrough(void* nsWindow, bool through) {
    ((__bridge NSWindow*)nsWindow).ignoresMouseEvents = through ? YES : NO;
}

struct Splash::Impl {
    NSWindow* window = nil;
    CALayer* words = nil;
    CALayer* mask = nil;
    CALayer* glint = nil;
    NSMutableArray<CALayer*>* bars = nil;
    CTFontRef font = nullptr;
    CGFloat scale = 2.0;
    std::string version;
    double delay = 0.0;
    CFTimeInterval created = 0.0;

    ~Impl() {
        if (font != nullptr) {
            CFRelease(font);
        }
        [window orderOut:nil];
        [CATransaction flush];
    }
};

std::unique_ptr<Splash> Splash::create(const SplashDesc& desc) {
    @autoreleasepool {
        if (NSScreen.screens.count == 0) {
            return nullptr;
        }
        NSScreen* screen = NSScreen.screens.firstObject; // where the main window opens
        auto impl = std::make_unique<Impl>();
        impl->scale = screen.backingScaleFactor;
        impl->version = desc.version;
        impl->delay = desc.delay;

        const auto embedded = ui::kit::interRegular();
        CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, embedded.data, static_cast<CFIndex>(embedded.size),
                                                     kCFAllocatorNull);
        CTFontDescriptorRef descriptor = CTFontManagerCreateFontDescriptorFromData(data);
        impl->font = descriptor != nullptr ? CTFontCreateWithFontDescriptor(descriptor, 12.0, nullptr)
                                           : CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 12.0, nullptr);
        if (descriptor != nullptr) {
            CFRelease(descriptor);
        }
        CFRelease(data);

        const NSRect frame = NSMakeRect(std::floor(NSMidX(screen.frame) - kCardW / 2 - kMargin),
                                        std::floor(NSMidY(screen.frame) - kCardH / 2 - kMargin), kCardW + 2 * kMargin,
                                        kCardH + 2 * kMargin);
        NSWindow* window = [[NSWindow alloc] initWithContentRect:frame
                                                       styleMask:NSWindowStyleMaskBorderless
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        window.releasedWhenClosed = NO;
        window.opaque = NO;
        window.backgroundColor = NSColor.clearColor;
        window.hasShadow = NO;
        window.movableByWindowBackground = YES;
        window.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace;
        impl->window = window;

        NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
        CALayer* root = [CALayer layer];
        view.layer = root;
        view.wantsLayer = YES;
        window.contentView = view;

        CALayer* card = [CALayer layer];
        card.frame = CGRectMake(kMargin, kMargin, kCardW, kCardH);
        CGColorRef black = colour(0, 0, 0);
        card.shadowColor = black;
        CGColorRelease(black);
        card.shadowOpacity = 0.6;
        card.shadowRadius = 40.0;
        card.shadowOffset = CGSizeMake(0, -30);
        CGPathRef outline = CGPathCreateWithRoundedRect(card.bounds, 14, 14, nullptr);
        card.shadowPath = outline;
        CGPathRelease(outline);
        [root addSublayer:card];

        CAGradientLayer* ground = [CAGradientLayer layer];
        ground.frame = card.bounds;
        CGColorRef top = colour(0x1d, 0x1b, 0x33), low = colour(0x0c, 0x0d, 0x16), bottom = colour(0x07, 0x08, 0x0e),
                   ring = colour(255, 255, 255, 0.12);
        ground.colors = @[ (__bridge id)top, (__bridge id)low, (__bridge id)bottom ];
        ground.locations = @[ @0.0, @0.7, @1.0 ];
        ground.startPoint = CGPointMake(0.5, 1.0);
        ground.endPoint = CGPointMake(0.5, 0.0);
        ground.cornerRadius = 14.0;
        ground.borderColor = ring;
        ground.borderWidth = 1.0;
        CGColorRelease(top);
        CGColorRelease(low);
        CGColorRelease(bottom);
        CGColorRelease(ring);
        [card addSublayer:ground];

        const CGFloat s = impl->scale;
        [card addSublayer:pictureLayer(cardPicture(s, [](CGContextRef c) { drawLettering(c); }), s)];
        [card addSublayer:pictureLayer(cardPicture(s, [](CGContextRef c) { drawBars(c, false); }), s)];
        CALayer* lit = pictureLayer(cardPicture(s, [](CGContextRef c) { drawBars(c, true); }), s);
        impl->mask = [CALayer layer];
        impl->mask.frame = lit.bounds;
        impl->bars = [NSMutableArray array];
        CGColorRef solid = colour(255, 255, 255);
        for (int i = 0; i < kBars; ++i) {
            CALayer* bar = [CALayer layer];
            bar.frame = CGRectInset(onCard(barRect(i)), -0.5, -0.5);
            bar.backgroundColor = solid;
            bar.opacity = 0.0;
            [impl->mask addSublayer:bar];
            [impl->bars addObject:bar];
        }
        lit.mask = impl->mask;
        [card addSublayer:lit];

        // The glint on the bar being filled: macOS pulses it, so something moves even while nothing lands.
        impl->glint = [CALayer layer];
        impl->glint.frame = onCard(barRect(0));
        impl->glint.backgroundColor = solid;
        impl->glint.opacity = 0.0;
        CGColorRelease(solid);
        CABasicAnimation* pulse = [CABasicAnimation animationWithKeyPath:@"opacity"];
        pulse.fromValue = @0.04;
        pulse.toValue = @0.38;
        pulse.duration = 0.7;
        pulse.autoreverses = YES;
        pulse.repeatCount = HUGE_VALF;
        pulse.removedOnCompletion = NO;
        [impl->glint addAnimation:pulse forKey:@"pulse"];
        [card addSublayer:impl->glint];

        impl->words = [CALayer layer];
        impl->words.frame = CGRectMake(0, 0, kCardW, kCardH);
        impl->words.contentsScale = s;
        [card addSublayer:impl->words];
        CGImageRef words = cardPicture(
            s, [&](CGContextRef c) { drawWords(c, impl->font, desc.words, desc.version); });
        impl->words.contents = (__bridge id)words;
        CGImageRelease(words);

        impl->created = CACurrentMediaTime();
        if (desc.delay > 0.0) {
            CABasicAnimation* appear = [CABasicAnimation animationWithKeyPath:@"opacity"];
            appear.fromValue = @0.0;
            appear.toValue = @1.0;
            appear.beginTime = [root convertTime:impl->created fromLayer:nil] + desc.delay;
            appear.duration = 0.12;
            appear.fillMode = kCAFillModeBackwards;
            [card addAnimation:appear forKey:@"appear"];
        }
        [window orderFrontRegardless];
        [NSApp activate];
        [window displayIfNeeded];
        [CATransaction flush];
        return std::unique_ptr<Splash>(new Splash(std::move(impl)));
    }
}

Splash::Splash(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Splash::~Splash() = default;

void Splash::setProgress(double fraction) {
    @autoreleasepool {
        const double lit = std::clamp(fraction, 0.0, 1.0) * kBars;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (int i = 0; i < kBars; ++i) {
            impl_->bars[static_cast<NSUInteger>(i)].opacity = static_cast<float>(std::clamp(lit - i, 0.0, 1.0));
        }
        const int leading = std::min(kBars - 1, static_cast<int>(lit));
        impl_->glint.frame = onCard(barRect(leading));
        impl_->glint.hidden = fraction >= 1.0;
        [CATransaction commit];
        [CATransaction flush];
    }
}

void Splash::setWords(const std::string& words) {
    @autoreleasepool {
        CGImageRef picture = cardPicture(
            impl_->scale, [&](CGContextRef c) { drawWords(c, impl_->font, words, impl_->version); });
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        impl_->words.contents = (__bridge id)picture;
        [CATransaction commit];
        [CATransaction flush];
        CGImageRelease(picture);
    }
}

void Splash::raise() {
    [impl_->window orderFrontRegardless];
}

double Splash::shownFor() const { return std::max(0.0, CACurrentMediaTime() - impl_->created - impl_->delay); }

} // namespace avgen::platform
