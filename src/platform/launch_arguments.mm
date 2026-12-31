#include "platform/launch_arguments.hpp"

#import <Foundation/Foundation.h>

namespace avgen::platform {

void keepArgumentsFromBeingOpened() {
    @autoreleasepool {
        [NSUserDefaults.standardUserDefaults registerDefaults:@{@"NSTreatUnknownArgumentsAsOpen" : @"NO"}];
    }
}

} // namespace avgen::platform
