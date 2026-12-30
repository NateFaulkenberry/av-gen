// Sparkle behind updates::Installer (ADR-3417). Only in the ready-built app (AVGEN_PACKAGE_APP). None of Sparkle's windows is used and
// its own schedule is off: when to look and what to say is updates.cpp's.
//
// How Sparkle 2 installs: once an update is prepared, its helper Autoupdate waits for AV Gen to end and then swaps the app. The answer
// to showReadyToInstallAndRelaunch is held back until then. "Install" ends AV Gen and opens it again; "Skip" there makes the
// helper throw the update away, without marking the version as skipped.

#include "app/updates/updates.hpp"
#include "core/log.hpp"

#import <AppKit/AppKit.h>
#import <Security/Security.h>
#import <Sparkle/Sparkle.h>

#include <filesystem>
#include <vector>

#include <csignal>
#include <libproc.h>
#include <unistd.h>

using avgen::app::updates::Found;
using avgen::app::updates::Installer;
using avgen::app::updates::Trouble;

namespace {

std::string text(NSString* s) { return s != nil && s.UTF8String != nullptr ? std::string(s.UTF8String) : std::string(); }

// The team a program is signed by, or empty for an ad-hoc signature.
std::string teamOf(SecStaticCodeRef code) {
    CFDictionaryRef info = nullptr;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) != errSecSuccess) {
        return {};
    }
    NSDictionary* dict = CFBridgingRelease(info);
    return text(dict[(__bridge NSString*)kSecCodeInfoTeamIdentifier]);
}

// Is the app at `url` AV Gen `version`, whole, notarized by Apple and signed by the team that signed this one? Sparkle has checked the
// download with the update key by now, and does not ask this.
std::string whyNotOurs(NSURL* url, const std::string& version) {
    SecCodeRef self = nullptr;
    SecStaticCodeRef selfStatic = nullptr;
    SecStaticCodeRef code = nullptr;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &self) != errSecSuccess || SecCodeCopyStaticCode(self, kSecCSDefaultFlags, &selfStatic) != errSecSuccess) {
        return "this app's own signature cannot be read";
    }
    const std::string team = teamOf(selfStatic);
    CFRelease(selfStatic);
    CFRelease(self);
    if (SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code) != errSecSuccess) {
        return "it is not signed";
    }
    NSString* rule = @"identifier \"com.avgen.avgen\"";
    if (!team.empty()) { // a rehearsal's ad-hoc app has none, and can only be updated by another one
        rule = [NSString stringWithFormat:@"%@ and anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.6] exists and "
                                          @"certificate leaf[field.1.2.840.113635.100.6.1.13] exists and "
                                          @"certificate leaf[subject.OU] = \"%s\" and notarized", rule, team.c_str()];
    }
    SecRequirementRef requirement = nullptr;
    OSStatus status = SecRequirementCreateWithString((__bridge CFStringRef)rule, kSecCSDefaultFlags, &requirement);
    if (status == errSecSuccess) {
        status = SecStaticCodeCheckValidity(code, kSecCSCheckAllArchitectures | kSecCSCheckNestedCode | kSecCSStrictValidate, requirement);
        CFRelease(requirement);
    }
    const std::string theirs = teamOf(code);
    CFRelease(code);
    if (status != errSecSuccess) {
        return fmt::format("its signature is not ours (error {})", static_cast<int>(status));
    }
    if (theirs != team) {
        return "it is signed by another team";
    }
    NSDictionary* info = [NSDictionary dictionaryWithContentsOfURL:[url URLByAppendingPathComponent:@"Contents/Info.plist"]];
    if (text(info[@"CFBundleVersion"]) != version || text(info[@"CFBundleShortVersionString"]) != version) {
        return "it is not the version the feed names";
    }
    return {};
}

// Where Sparkle has put the prepared app: exactly one is there, since it clears the folder before each.
NSURL* preparedApp() {
    NSURL* caches = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL* root = [caches URLByAppendingPathComponent:[NSBundle.mainBundle.bundleIdentifier stringByAppendingString:@"/org.sparkle-project.Sparkle/Installation"]];
    NSURL* found = nil;
    NSDate* newest = nil;
    for (NSURL* one in [NSFileManager.defaultManager contentsOfDirectoryAtURL:root includingPropertiesForKeys:nil options:0 error:nil]) {
        for (NSURL* two in [NSFileManager.defaultManager contentsOfDirectoryAtURL:one includingPropertiesForKeys:nil options:0 error:nil]) {
            NSURL* app = [two URLByAppendingPathComponent:@"AV Gen.app" isDirectory:YES];
            NSDate* made = [NSFileManager.defaultManager attributesOfItemAtPath:two.path error:nil].fileCreationDate;
            if (made != nil && [NSFileManager.defaultManager fileExistsAtPath:app.path] && (newest == nil || [made compare:newest] == NSOrderedDescending)) {
                found = app;
                newest = made;
            }
        }
    }
    return found;
}

} // namespace

@interface AVGenUpdateDriver : NSObject <SPUUserDriver, SPUUpdaterDelegate> {
@public
    Installer* owner;
    Found current;
}
@property(nonatomic, copy) void (^readyReply)(SPUUserUpdateChoice);
@property(nonatomic, copy) void (^cancelDownload)(void);
@property(nonatomic) BOOL resumed;  // the reply held is the one of showUpdateFound, for an update an earlier run prepared
@property(nonatomic) BOOL dropping; // whatever comes next is thrown away
@property(nonatomic) BOOL working;
@end

@implementation AVGenUpdateDriver

- (void)over:(Trouble)trouble why:(NSString*)why {
    self.working = NO;
    if (!self.dropping && owner->events.failed) {
        owner->events.failed(trouble, text(why));
    }
}

- (void)letGo {
    if (self.cancelDownload != nil) {
        void (^cancel)(void) = self.cancelDownload;
        self.cancelDownload = nil;
        cancel();
    }
    if (self.readyReply != nil) {
        void (^reply)(SPUUserUpdateChoice) = self.readyReply;
        self.readyReply = nil;
        reply(SPUUserUpdateChoiceSkip);
        if (self.resumed) { // there "Skip" is also remembered, which we never want
            dispatch_async(dispatch_get_main_queue(), ^{
                for (NSString* key in @[ @"SUSkippedVersion", @"SUSkippedMajorVersion", @"SUSkippedMajorSubreleaseVersion" ]) {
                    [NSUserDefaults.standardUserDefaults removeObjectForKey:key];
                }
            });
        }
    }
}

- (void)prepared:(void (^)(SPUUserUpdateChoice))reply {
    self.cancelDownload = nil;
    self.readyReply = reply;
    if (self.dropping) {
        [self letGo];
        return;
    }
    NSURL* app = preparedApp();
    const std::string why = app == nil ? "the prepared app is not where it should be" : whyNotOurs(app, current.version);
    if (!why.empty()) {
        [self letGo];
        [self over:Trouble::NotGenuine why:[NSString stringWithFormat:@"the prepared %s was thrown away: %s", current.version.c_str(), why.c_str()]];
        return;
    }
    owner->events.ready(current);
}

// ---- SPUUserDriver -----------------------------------------------------------------------------------------------------

- (void)showUpdatePermissionRequest:(SPUUpdatePermissionRequest*)request reply:(void (^)(SUUpdatePermissionResponse*))reply {
    reply([[SUUpdatePermissionResponse alloc] initWithAutomaticUpdateChecks:NO sendSystemProfile:NO]);
}
- (void)showUserInitiatedUpdateCheckWithCancellation:(void (^)(void))cancellation {
}
- (void)showUpdateFoundWithAppcastItem:(SUAppcastItem*)item state:(SPUUserUpdateState*)state reply:(void (^)(SPUUserUpdateChoice))reply {
    current = Found{text(item.versionString), text(item.itemDescription), item.contentLength};
    self.resumed = state.stage == SPUUserUpdateStageInstalling;
    if (self.resumed) {
        [self prepared:reply];
        return;
    }
    const bool take = !self.dropping && owner->events.found(current);
    reply(take ? SPUUserUpdateChoiceInstall : SPUUserUpdateChoiceDismiss);
}
- (void)showUpdateReleaseNotesWithDownloadData:(SPUDownloadData*)downloadData {
}
- (void)showUpdateReleaseNotesFailedToDownloadWithError:(NSError*)error {
}
- (void)showUpdateNotFoundWithError:(NSError*)error acknowledgement:(void (^)(void))acknowledgement {
    acknowledgement(); // the delegate is told as well, below
}
- (void)showUpdaterError:(NSError*)error acknowledgement:(void (^)(void))acknowledgement {
    acknowledgement();
}
- (void)showDownloadInitiatedWithCancellation:(void (^)(void))cancellation {
    self.cancelDownload = cancellation;
    if (self.dropping) {
        [self letGo];
    }
}
- (void)showDownloadDidReceiveExpectedContentLength:(uint64_t)expectedContentLength {
}
- (void)showDownloadDidReceiveDataOfLength:(uint64_t)length {
}
- (void)showDownloadDidStartExtractingUpdate {
    self.cancelDownload = nil;
}
- (void)showExtractionReceivedProgress:(double)progress {
}
- (void)showReadyToInstallAndRelaunch:(void (^)(SPUUserUpdateChoice))reply {
    [self prepared:reply];
}
- (void)showInstallingUpdateWithApplicationTerminated:(BOOL)applicationTerminated retryTerminatingApplication:(void (^)(void))retryTerminatingApplication {
    if (!self.dropping && owner->events.quitNow) {
        owner->events.quitNow();
    }
}
- (void)showUpdateInstalledAndRelaunched:(BOOL)relaunched acknowledgement:(void (^)(void))acknowledgement {
    acknowledgement();
}
- (void)dismissUpdateInstallation {
    self.cancelDownload = nil;
    self.readyReply = nil;
}

// ---- SPUUpdaterDelegate ------------------------------------------------------------------------------------------------

- (BOOL)updaterShouldPromptForPermissionToCheckForUpdates:(SPUUpdater*)updater {
    return NO;
}
- (NSArray<NSString*>*)allowedSystemProfileKeysForUpdater:(SPUUpdater*)updater {
    return @[]; // nothing about this Mac is sent
}
- (void)updaterDidNotFindUpdate:(SPUUpdater*)updater error:(NSError*)error {
    self.working = NO;
    if (!self.dropping && owner->events.none) {
        owner->events.none();
    }
}
- (void)updater:(SPUUpdater*)updater didAbortWithError:(NSError*)error {
    if (error.code == SUNoUpdateError) {
        return; // said above
    }
    // The reason is in the innermost error: Sparkle's outer ones are for its own windows.
    NSMutableArray<NSString*>* said = [NSMutableArray array];
    bool network = false;
    for (NSError* e = error; e != nil; e = e.userInfo[NSUnderlyingErrorKey]) {
        [said addObject:[NSString stringWithFormat:@"%@ (%@ %ld)", e.localizedDescription, e.domain, static_cast<long>(e.code)]];
        network = network || [e.domain isEqualToString:NSURLErrorDomain];
    }
    const NSInteger code = error.code;
    const bool forged = code == SUSignatureError || code == SUValidationError || code == SUAppcastParseError || code == SUInsufficientSigningError;
    [self over:network ? Trouble::Unreachable : forged ? Trouble::NotGenuine : Trouble::Other why:[said componentsJoinedByString:@": "]];
}
- (void)updater:(SPUUpdater*)updater didFinishUpdateCycleForUpdateCheck:(SPUUpdateCheck)updateCheck error:(NSError*)error {
    self.working = NO;
    self.dropping = NO;
}
@end

namespace avgen::app::updates {

namespace {

class SparkleInstaller final : public Installer {
public:
    explicit SparkleInstaller(std::string appFolder) : appFolder_(std::move(appFolder)) {
        driver_ = [[AVGenUpdateDriver alloc] init];
        driver_->owner = this;
        updater_ = [[SPUUpdater alloc] initWithHostBundle:NSBundle.mainBundle applicationBundle:NSBundle.mainBundle userDriver:driver_ delegate:driver_];
        updater_.userAgentString = @"AVGen-Updater"; // no version and no name of this Mac
    }
    ~SparkleInstaller() override { driver_.dropping = YES; }

    void check() override {
        if (!started_) {
            NSError* error = nil;
            if (![updater_ startUpdater:&error]) {
                events.failed(Trouble::Other, "Sparkle did not start: " + text(error.localizedDescription));
                return;
            }
            started_ = true;
        }
        if (updater_.sessionInProgress || driver_.working) {
            events.failed(Trouble::Other, "the check before this one has not ended");
            return;
        }
        driver_.dropping = NO;
        driver_.working = YES;
        [updater_ checkForUpdatesInBackground];
    }

    void drop() override {
        driver_.dropping = YES;
        [driver_ letGo];
    }

    void restart() override {
        if (driver_.readyReply != nil) {
            void (^reply)(SPUUserUpdateChoice) = driver_.readyReply;
            driver_.readyReply = nil;
            reply(SPUUserUpdateChoiceInstall);
        }
    }

    bool armed() const override { return !helpers().empty(); }

    void disarm() override {
        for (const pid_t pid : helpers()) {
            ::kill(pid, SIGKILL); // it only waits; what it prepared is cleared before the next one
        }
    }

private:
    // This app's own Autoupdate, running as this person.
    [[nodiscard]] std::vector<pid_t> helpers() const {
        std::vector<pid_t> pids(static_cast<std::size_t>(std::max(0, ::proc_listallpids(nullptr, 0))) + 64);
        const int count = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
        std::vector<pid_t> out;
        for (int i = 0; i < count; ++i) {
            char path[PROC_PIDPATHINFO_MAXSIZE] = {};
            const pid_t pid = pids[static_cast<std::size_t>(i)];
            if (pid > 0 && ::proc_pidpath(pid, path, sizeof path) > 0 &&
                std::string_view(path) == appFolder_ + "/Contents/Frameworks/Sparkle.framework/Versions/B/Autoupdate") {
                out.push_back(pid);
            }
        }
        return out;
    }

    std::string appFolder_;
    AVGenUpdateDriver* driver_ = nil;
    SPUUpdater* updater_ = nil;
    bool started_ = false;
};

} // namespace

std::unique_ptr<Installer> makeInstaller(const std::string& appFolder) { return std::make_unique<SparkleInstaller>(appFolder); }

std::string publicUpdateKey() { return text([NSBundle.mainBundle objectForInfoDictionaryKey:@"SUPublicEDKey"]); }

bool readyBuilt() { return true; }

} // namespace avgen::app::updates
