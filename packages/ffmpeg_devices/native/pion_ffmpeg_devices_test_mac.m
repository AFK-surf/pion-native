#include "pion_ffmpeg_devices_test_mac.h"

#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <CoreAudio/CoreAudio.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach_time.h>
#include <time.h>

int on_main_thread(int (*run)(int, char **), int argc, char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSThread *t = [[NSThread alloc] initWithBlock:^{
          int st = run(argc, argv);
          dispatch_async(dispatch_get_main_queue(), ^{ // where AppKit is not in the middle of something
            exit(st);
          });
        }];
        t.stackSize = 8 << 20;
        [t start];
        [NSApp run];
    }
    return 1;
}

static NSWindow *g_window;
int screen_open(void) {
    dispatch_sync(dispatch_get_main_queue(), ^{
      NSRect s = NSScreen.screens.firstObject.frame;
      g_window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, s.size.height - 160, 160, 160)
                                             styleMask:NSWindowStyleMaskBorderless
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
      g_window.level = NSScreenSaverWindowLevel;
      g_window.releasedWhenClosed = NO;
      // Else the system turns the colours into those of the screen.
      g_window.colorSpace = NSScreen.screens.firstObject.colorSpace;
      [g_window orderFrontRegardless];
    });
    return g_window != nil;
}
void screen_fill(uint32_t rgb) {
    dispatch_sync(dispatch_get_main_queue(), ^{
      const CGFloat c[4] = {(rgb >> 16 & 255) / 255.0, (rgb >> 8 & 255) / 255.0, (rgb & 255) / 255.0, 1};
      g_window.backgroundColor = [NSColor colorWithColorSpace:g_window.colorSpace components:c count:4];
      [g_window display];
      [CATransaction flush];
    });
}
void screen_close(void) {
    dispatch_sync(dispatch_get_main_queue(), ^{
      [g_window close];
      g_window = nil;
    });
}

static AVAudioEngine *g_engine;
static AVAudioPlayerNode *g_player;
static AVAudioPCMBuffer *g_beep;
int sound_open(const char *device) {
    AudioDeviceID id = kAudioObjectUnknown;
    CFStringRef uid = (__bridge CFStringRef)@(device);
    UInt32 size = sizeof(id);
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &size, &id) != noErr || id == kAudioObjectUnknown) {
        return 0;
    }
    g_engine = [[AVAudioEngine alloc] init];
    if (![g_engine.outputNode.AUAudioUnit setDeviceID:id error:NULL]) {
        return 0;
    }
    AVAudioFormat *f = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:2];
    g_beep = [[AVAudioPCMBuffer alloc] initWithPCMFormat:f frameCapacity:4800];
    g_beep.frameLength = 4800;
    for (int i = 0; i < 4800; i++) {
        g_beep.floatChannelData[0][i] = g_beep.floatChannelData[1][i] = (float)(0.4 * sin(i * 2 * 3.14159265358979 / 48));
    }
    g_player = [[AVAudioPlayerNode alloc] init];
    [g_engine attachNode:g_player];
    [g_engine connect:g_player to:g_engine.mainMixerNode format:f];
    if (![g_engine startAndReturnError:NULL]) {
        return 0;
    }
    [g_player play];
    return 1;
}
void sound_beep(int64_t at_us) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int64_t left = at_us * 1000 - ((int64_t)t.tv_sec * 1000000000 + t.tv_nsec);
    uint64_t host = mach_absolute_time() + [AVAudioTime hostTimeForSeconds:(double)left / 1e9];
    [g_player scheduleBuffer:g_beep atTime:[AVAudioTime timeWithHostTime:host] options:0 completionHandler:nil];
}
void sound_close(void) { [g_engine stop]; }
