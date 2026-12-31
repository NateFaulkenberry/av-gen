#include "platform/microphone.hpp"

#import <AVFoundation/AVFoundation.h>

namespace avgen::platform {

bool microphoneRefused() {
    const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    return status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted;
}

} // namespace avgen::platform
