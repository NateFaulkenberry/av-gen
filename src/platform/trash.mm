#include "platform/trash.hpp"

#import <Foundation/Foundation.h>

namespace avgen::platform {

Result<void> moveToTrash(const std::filesystem::path& path) {
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        NSError* error = nil;
        if (![[NSFileManager defaultManager] trashItemAtURL:url resultingItemURL:nil error:&error]) {
            return fail("it could not be moved to the Trash: {}", error.localizedDescription.UTF8String);
        }
        return {};
    }
}

} // namespace avgen::platform
