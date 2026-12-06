// A DYLD interposer that logs every call a test process makes into the system frameworks the GPU suite shares
// (ADR-2390): Metal device creation, CoreVideo pixel-buffer pools, VideoToolbox sessions, CoreMIDI clients and
// sources, and CoreAudio device I/O. It exists to CHECK the [needs-lock] tagging at runtime: run the untagged CPU
// suite with it and the log must stay empty. It records the time and the symbol; tools/gate/probe-report.py maps the
// times onto cases using the XML reporter's per-case durations.
//
//   clang -dynamiclib -o framework_probe.dylib tools/gate/framework_probe.c \
//       -framework CoreFoundation -framework CoreVideo -framework CoreMIDI -framework CoreAudio \
//       -framework VideoToolbox -framework Metal
//   AVGEN_PROBE_LOG=/path/probe.log DYLD_INSERT_LIBRARIES=$PWD/framework_probe.dylib avgen_tests ...
//
// Never part of any build target. Standard C plus the frameworks it names.
#include <CoreAudio/CoreAudio.h>
#include <CoreMIDI/CoreMIDI.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { const void* replacement; const void* replacee; } _interpose_##_replacee \
    __attribute__((section("__DATA,__interpose"))) = { (const void*)(unsigned long)&_replacement, (const void*)(unsigned long)&_replacee };

static char g_path[1024];

static void note(const char* sym) {
    static FILE* f = NULL;
    if (!f) {
        f = fopen(g_path[0] ? g_path : "/dev/null", "a");
        if (f) setvbuf(f, NULL, _IOLBF, 0);
    }
    if (!f) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(f, "%ld.%06ld %d %s\n", (long)ts.tv_sec, (long)(ts.tv_nsec / 1000), (int)getpid(), sym);
}

// AVGEN_PROBE_LOG=<file> logs there; AVGEN_PROBE_LOG=shard logs to $TMPDIR/probe.log, read BEFORE the test binary's
// per-process TMPDIR listener replaces TMPDIR, so a sharded run (tools/ci/catch2_run.py gives each shard its own
// TMPDIR) leaves one log beside each shard's XML.
__attribute__((constructor)) static void probe_start(void) {
    const char* p = getenv("AVGEN_PROBE_LOG");
    if (p && strcmp(p, "shard") == 0) {
        const char* t = getenv("TMPDIR");
        snprintf(g_path, sizeof g_path, "%s%sprobe.log", t ? t : "/tmp", (t && t[strlen(t) - 1] == '/') ? "" : "/");
    } else if (p) {
        snprintf(g_path, sizeof g_path, "%s", p);
    }
    note("PROCESS_START");
}

static CVReturn my_CVPixelBufferPoolCreate(CFAllocatorRef a, CFDictionaryRef b, CFDictionaryRef c, CVPixelBufferPoolRef* d) {
    note("CVPixelBufferPoolCreate");
    return CVPixelBufferPoolCreate(a, b, c, d);
}
DYLD_INTERPOSE(my_CVPixelBufferPoolCreate, CVPixelBufferPoolCreate)

static OSStatus my_VTCompressionSessionCreate(CFAllocatorRef a, int32_t w, int32_t h, CMVideoCodecType t, CFDictionaryRef s,
                                              CFDictionaryRef i, CFAllocatorRef c, VTCompressionOutputCallback cb, void* r,
                                              VTCompressionSessionRef* out) {
    note("VTCompressionSessionCreate");
    return VTCompressionSessionCreate(a, w, h, t, s, i, c, cb, r, out);
}
DYLD_INTERPOSE(my_VTCompressionSessionCreate, VTCompressionSessionCreate)

static OSStatus my_MIDIClientCreate(CFStringRef n, MIDINotifyProc p, void* r, MIDIClientRef* o) {
    note("MIDIClientCreate");
    return MIDIClientCreate(n, p, r, o);
}
DYLD_INTERPOSE(my_MIDIClientCreate, MIDIClientCreate)

static OSStatus my_MIDISourceCreate(MIDIClientRef c, CFStringRef n, MIDIEndpointRef* o) {
    note("MIDISourceCreate");
    return MIDISourceCreate(c, n, o);
}
DYLD_INTERPOSE(my_MIDISourceCreate, MIDISourceCreate)

static OSStatus my_AudioDeviceCreateIOProcID(AudioObjectID d, AudioDeviceIOProc p, void* c, AudioDeviceIOProcID* o) {
    note("AudioDeviceCreateIOProcID");
    return AudioDeviceCreateIOProcID(d, p, c, o);
}
DYLD_INTERPOSE(my_AudioDeviceCreateIOProcID, AudioDeviceCreateIOProcID)

static OSStatus my_AudioDeviceStart(AudioObjectID d, AudioDeviceIOProcID p) {
    note("AudioDeviceStart");
    return AudioDeviceStart(d, p);
}
DYLD_INTERPOSE(my_AudioDeviceStart, AudioDeviceStart)

// Metal is reached through dlsym so this file needs no Objective-C: any process that creates a device passes here.
extern void* MTLCreateSystemDefaultDevice(void) __attribute__((weak_import));
extern void* MTLCopyAllDevices(void) __attribute__((weak_import));
static void* my_MTLCreateSystemDefaultDevice(void) {
    note("MTLCreateSystemDefaultDevice");
    return MTLCreateSystemDefaultDevice();
}
static void* my_MTLCopyAllDevices(void) {
    note("MTLCopyAllDevices");
    return MTLCopyAllDevices();
}
DYLD_INTERPOSE(my_MTLCreateSystemDefaultDevice, MTLCreateSystemDefaultDevice)
DYLD_INTERPOSE(my_MTLCopyAllDevices, MTLCopyAllDevices)
