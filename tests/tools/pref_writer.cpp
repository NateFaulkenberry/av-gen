// Saves one preference through CFPreferences, the way an application does (the value goes to the cfprefsd daemon, which
// writes ~/Library/Preferences/<domain>.plist for the user). For the art sandbox's negative test: a run must not be able
// to change the person's preferences through the daemon, which no file rule covers.
//
//   avgen_pref_writer <domain>    exit 0 when the save reached the daemon, 3 when it did not, 2 on a usage error
#include <CoreFoundation/CoreFoundation.h>

int main(int argc, char** argv) {
    if (argc != 2) {
        return 2;
    }
    CFStringRef domain = CFStringCreateWithCString(nullptr, argv[1], kCFStringEncodingUTF8);
    if (domain == nullptr) {
        return 2;
    }
    CFPreferencesSetAppValue(CFSTR("written"), CFSTR("by a sandboxed run"), domain);
    const Boolean saved = CFPreferencesAppSynchronize(domain);
    CFRelease(domain);
    return saved ? 0 : 3;
}
