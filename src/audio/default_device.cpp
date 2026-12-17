#include "audio/default_device.hpp"
#include "audio/default_device_ma.hpp"

#include "core/log.hpp"

#include <atomic>

#if defined(__APPLE__)
#include <CoreAudio/CoreAudio.h>
#endif

namespace avgen::audio {

namespace {

std::atomic<std::uint64_t> g_output{0};
std::atomic<std::uint64_t> g_input{0};

#if defined(__APPLE__)
OSStatus onDefaultChanged(AudioObjectID, UInt32 count, const AudioObjectPropertyAddress* addresses, void*) {
    // Core Audio's notification thread: set an atomic, nothing else.
    for (UInt32 i = 0; i < count; ++i) {
        if (addresses[i].mSelector == kAudioHardwarePropertyDefaultOutputDevice) {
            g_output.fetch_add(1, std::memory_order_acq_rel);
        } else if (addresses[i].mSelector == kAudioHardwarePropertyDefaultInputDevice) {
            g_input.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    return noErr;
}

void ensureListener() {
    static const bool registered = [] {
        const AudioObjectPropertyAddress out{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
        const AudioObjectPropertyAddress in{kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal,
                                            kAudioObjectPropertyElementMain};
        const OSStatus a = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &out, &onDefaultChanged, nullptr);
        const OSStatus b = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &in, &onDefaultChanged, nullptr);
        if (a != noErr || b != noErr) {
            log::warn("audio: could not listen for default-device changes ({}, {})", static_cast<int>(a), static_cast<int>(b));
        }
        return true;
    }();
    (void)registered;
}
#else
void ensureListener() {}
#endif

} // namespace

std::optional<ma_device_id> resolveDefaultDevice(bool output) {
    ma_context context;
    if (ma_context_init(nullptr, 0, nullptr, &context) != MA_SUCCESS) {
        return std::nullopt;
    }
    std::optional<ma_device_id> found;
    ma_device_info* playback = nullptr;
    ma_uint32 playbackCount = 0;
    ma_device_info* capture = nullptr;
    ma_uint32 captureCount = 0;
    if (ma_context_get_devices(&context, &playback, &playbackCount, &capture, &captureCount) == MA_SUCCESS) {
        const ma_device_info* list = output ? playback : capture;
        const ma_uint32 count = output ? playbackCount : captureCount;
        for (ma_uint32 i = 0; i < count && !found; ++i) {
            if (list[i].isDefault != MA_FALSE) {
                found = list[i].id; // the first, if a backend names two
            }
        }
    }
    ma_context_uninit(&context);
    return found;
}

std::uint64_t defaultDeviceGeneration(bool output) {
    ensureListener();
    return (output ? g_output : g_input).load(std::memory_order_acquire);
}

void noteDefaultDeviceChangedForTest(bool output) {
    (output ? g_output : g_input).fetch_add(1, std::memory_order_acq_rel);
}

} // namespace avgen::audio
