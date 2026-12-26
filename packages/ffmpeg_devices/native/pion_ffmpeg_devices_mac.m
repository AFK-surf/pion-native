// Cameras, microphones and screens of macOS, through AVFoundation.
//
// FFmpeg has a device for this (`avfoundation`), which is not used: it waits for the first picture for ever, since 9.1
// for every other one too, and cannot be told to stop; before 9.1 it loses sound without a word when nobody takes it at
// once; and a camera with 30 pictures a second does not open unless it is asked for just that.
//
// Each device has a session of its own. What it gives is copied into packets in the system's thread, since the system has
// only a few buffers and stops when they are all in use, and is taken from there by the device's thread in the bridge.
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#if !__has_feature(objc_arc)
#error "pion_ffmpeg_devices_mac.m must be compiled with -fobjc-arc"
#endif

#include "../../ffmpeg/native/pion_ffmpeg.h"
#include "../../ffmpeg/native/pion_ffmpeg_system.h"
#include "pion_ffmpeg_devices.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <time.h>

// Screens come through `AVCaptureScreenInput`, which is no older way than it looks: the SDK of macOS 26 does not call it
// deprecated, and it goes on giving pictures while nothing changes. ScreenCaptureKit, from macOS 12.3 on, gives none then,
// only a word that there is none. Whoever has to change over one day: it runs on GitHub's machines too.

#define MOST_PICTURES 8
#define MOST_SOUNDS 256 // 10 ms each, as a rule
#define LOOK_US 100000  // between two looks whether the device is still there

static int64_t now_us(void) { // that of pion_ffmpeg.c
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

// ---------------------------------------------------------------------------------------------
// What there is
// ---------------------------------------------------------------------------------------------

// Older names, for the systems that know no others.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static AVCaptureDeviceType old_camera(void) { return AVCaptureDeviceTypeExternalUnknown; }
static AVCaptureDeviceType old_microphone(void) { return AVCaptureDeviceTypeBuiltInMicrophone; } // which means all of them
static CMClockRef old_clock(AVCaptureSession *s) { return s.masterClock; }
#pragma clang diagnostic pop

static NSArray<AVCaptureDevice *> *devices_of(int32_t kind) {
    NSMutableArray<AVCaptureDeviceType> *types = [NSMutableArray array];
    if (kind == PION_FFMPEG_DEVICES_CAMERA) {
        [types addObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
        if (@available(macOS 14.0, *)) {
            [types addObject:AVCaptureDeviceTypeExternal];
            [types addObject:AVCaptureDeviceTypeContinuityCamera];
        } else {
            [types addObject:old_camera()];
        }
    } else if (@available(macOS 14.0, *)) {
        [types addObject:AVCaptureDeviceTypeMicrophone];
    } else {
        [types addObject:old_microphone()];
    }
    AVMediaType media = kind == PION_FFMPEG_DEVICES_CAMERA ? AVMediaTypeVideo : AVMediaTypeAudio;
    return [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                                  mediaType:media
                                                                   position:AVCaptureDevicePositionUnspecified].devices;
}

// The size of a screen in pixels, as it stands. A mode does not say that the screen is turned.
static int size_of_screen(CGDirectDisplayID d, size_t *w, size_t *h) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
    if (mode == NULL) {
        return 0;
    }
    *w = CGDisplayModeGetPixelWidth(mode);
    *h = CGDisplayModeGetPixelHeight(mode);
    CGDisplayModeRelease(mode);
    CGRect r = CGDisplayBounds(d);
    if ((r.size.width > r.size.height) != (*w > *h)) {
        size_t was = *w;
        *w = *h;
        *h = was;
    }
    return *w > 0 && *h > 0;
}

void pion_ffmpeg_mac_list(int32_t kind, pion_ffmpeg_put_device_t put, void *to) {
    @autoreleasepool {
        if (kind == PION_FFMPEG_DEVICES_SCREEN) {
            CGDirectDisplayID all[32];
            uint32_t n = 0;
            if (CGGetActiveDisplayList(32, all, &n) != kCGErrorSuccess) {
                return;
            }
            for (uint32_t i = 0; i < n; i++) {
                size_t w = 0, h = 0;
                if (size_of_screen(all[i], &w, &h)) {
                    NSString *place = [NSString stringWithFormat:@"%u 0,0,%zux%zu", all[i], w, h];
                    NSString *name = CGDisplayIsBuiltin(all[i]) ? @"Built-in display" : [NSString stringWithFormat:@"Display %u", i + 1];
                    put(to, "mac-screen", place.UTF8String, name.UTF8String, all[i] == CGMainDisplayID());
                }
            }
            return;
        }
        int camera = kind == PION_FFMPEG_DEVICES_CAMERA;
        AVCaptureDevice *first = [AVCaptureDevice defaultDeviceWithMediaType:camera ? AVMediaTypeVideo : AVMediaTypeAudio];
        for (AVCaptureDevice *d in devices_of(kind)) {
            put(to, camera ? "mac-camera" : "mac-microphone", d.uniqueID.UTF8String, d.localizedName.UTF8String,
                [d.uniqueID isEqualToString:first.uniqueID]);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Permission
// ---------------------------------------------------------------------------------------------

int32_t pion_ffmpeg_mac_access(int32_t kind) {
    @autoreleasepool {
        if (kind == PION_FFMPEG_DEVICES_SCREEN) { // the system does not say whether it was ever asked
            return CGPreflightScreenCaptureAccess() ? PION_FFMPEG_DEVICES_ALLOWED : PION_FFMPEG_DEVICES_DENIED;
        }
        switch ([AVCaptureDevice authorizationStatusForMediaType:kind == PION_FFMPEG_DEVICES_CAMERA ? AVMediaTypeVideo : AVMediaTypeAudio]) {
        case AVAuthorizationStatusAuthorized: return PION_FFMPEG_DEVICES_ALLOWED;
        case AVAuthorizationStatusNotDetermined: return PION_FFMPEG_DEVICES_NOT_ASKED;
        default: return PION_FFMPEG_DEVICES_DENIED;
        }
    }
}

int32_t pion_ffmpeg_mac_ask(int32_t kind) {
    @autoreleasepool {
        if (kind == PION_FFMPEG_DEVICES_SCREEN) {
            return CGRequestScreenCaptureAccess() ? PION_FFMPEG_DEVICES_ALLOWED : PION_FFMPEG_DEVICES_DENIED;
        }
        int32_t now = pion_ffmpeg_mac_access(kind);
        if (now != PION_FFMPEG_DEVICES_NOT_ASKED) {
            return now;
        }
        // macOS ends an app that asks without saying what for. A program without a bundle asks in the name of the one that
        // started it, such as the terminal.
        int camera = kind == PION_FFMPEG_DEVICES_CAMERA;
        NSBundle *b = NSBundle.mainBundle;
        if ([b.bundlePath hasSuffix:@".app"] && [b objectForInfoDictionaryKey:camera ? @"NSCameraUsageDescription" : @"NSMicrophoneUsageDescription"] == nil) {
            return PION_FFMPEG_DEVICES_E_NO_PURPOSE;
        }
        [AVCaptureDevice requestAccessForMediaType:camera ? AVMediaTypeVideo : AVMediaTypeAudio
                                 completionHandler:^(BOOL granted) {
                                   (void)granted; // `access` says it from now on
                                 }];
        return pion_ffmpeg_mac_access(kind);
    }
}

// ---------------------------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------------------------

typedef struct came {
    pion_ffmpeg_piece_t piece;
    struct came *next;
} came_t;

@interface PionCapture : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate, AVCaptureAudioDataOutputSampleBufferDelegate>
@end

@implementation PionCapture {
  @public
    AVCaptureSession *session;
    AVCaptureDevice *device; // nil for a screen
    CGDirectDisplayID display;
    AVCaptureOutput *output;
    dispatch_queue_t queue;
    int isSound;
    // Of a screen: the part that is wanted, and what its values are in sRGB.
    int x, y, w, h;
    uint8_t toSrgb[256];
    int64_t halfPicture; // us: a change is seen at the next look, half a picture later on average
    int64_t looked;
    _Atomic int isStopping; // nothing that comes now is wanted, and the session may not be asked anything

    pthread_mutex_t lock;
    came_t *first, *last;
    int count;
    int32_t broken; // why nothing more can come: 0 or what `read` answers
    pion_ffmpeg_raw_t raw; // of what came first; `kind` is 0 until then
}

- (instancetype)init {
    self = [super init];
    if (self != nil) {
        pthread_mutex_init(&lock, NULL);
    }
    return self;
}

- (void)dealloc {
    while (first != NULL) {
        came_t *c = first;
        first = c->next;
        free(c->piece.data);
        free(c);
    }
    pthread_mutex_destroy(&lock);
}

- (int)breakWith:(int32_t)status {
    pthread_mutex_lock(&lock);
    broken = broken == 0 ? status : broken;
    pthread_mutex_unlock(&lock);
    return 0;
}

// macOS gives a screen in the colours of video, BT.709 as its ColorSync knows it, whatever is asked for: a grey of 128
// comes as 117. Programs and the other systems have sRGB, which has the same primaries, so a table for each value turns
// one into the other.
- (void)readColours:(CMSampleBufferRef)sample {
    CGColorSpaceRef from = CVImageBufferCreateColorSpaceFromAttachments(CMFormatDescriptionGetExtensions(CMSampleBufferGetFormatDescription(sample)));
    CGColorSpaceRef to = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    for (int i = 0; i < 256; i++) {
        toSrgb[i] = (uint8_t)i;
        if (from == NULL || to == NULL || CGColorSpaceGetNumberOfComponents(from) != 3) {
            continue;
        }
        const CGFloat grey[4] = {i / 255.0, i / 255.0, i / 255.0, 1};
        CGColorRef a = CGColorCreate(from, grey);
        CGColorRef b = a == NULL ? NULL : CGColorCreateCopyByMatchingToColorSpace(to, kCGRenderingIntentRelativeColorimetric, a, NULL);
        if (b != NULL && CGColorGetNumberOfComponents(b) == 4) {
            toSrgb[i] = (uint8_t)lrint(fmin(fmax(CGColorGetComponents(b)[1], 0), 1) * 255);
        }
        CGColorRelease(b);
        CGColorRelease(a);
    }
    CGColorSpaceRelease(to);
    CGColorSpaceRelease(from);
}

- (int)makeRoom:(int64_t)size in:(pion_ffmpeg_piece_t *)to {
    to->data = malloc((size_t)size + PION_FFMPEG_RAW_MORE);
    if (to->data == NULL) {
        [self breakWith:-ENOMEM];
        return 0;
    }
    memset(to->data + size, 0, PION_FFMPEG_RAW_MORE);
    to->size = size;
    return 1;
}

// Raw pictures without gaps between the rows. 0 = it is no use.
- (int)copyPicture:(CMSampleBufferRef)sample to:(pion_ffmpeg_piece_t *)to describe:(pion_ffmpeg_raw_t *)p {
    CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (image == NULL) {
        return 0;
    }
    int isScreen = device == nil;
    int fullWidth = (int)CVPixelBufferGetWidth(image), fullHeight = (int)CVPixelBufferGetHeight(image);
    int width = isScreen ? w : fullWidth, height = isScreen ? h : fullHeight;
    if (CVPixelBufferGetPixelFormatType(image) != (isScreen ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) ||
        x < 0 || y < 0 || width <= 0 || height <= 0 || width > fullWidth || height > fullHeight || x > fullWidth - width || y > fullHeight - height) {
        return [self breakWith:PION_FFMPEG_E_DEVICE_MODE]; // not what `openPictures` asked for
    }
    p->kind = isScreen ? PION_FFMPEG_RAW_BGR0 : PION_FFMPEG_RAW_NV12;
    p->width = width;
    p->height = height;
    if (isScreen && raw.kind == 0) {
        [self readColours:sample];
    }
    if (!isScreen) {
        CFTypeRef matrix = CMFormatDescriptionGetExtension(CMSampleBufferGetFormatDescription(sample), kCMFormatDescriptionExtension_YCbCrMatrix);
        p->matrix = matrix == NULL                                                   ? 2
                    : CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2) ? 1
                    : CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_2020)  ? 9
                    : CFEqual(matrix, kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4) ? 6
                                                                                   : 2;
    }
    if (!isScreen && CVPixelBufferGetPlaneCount(image) != 2) {
        return [self breakWith:PION_FFMPEG_E_DEVICE_MODE];
    }
    size_t across = (size_t)width, down = (size_t)height, half = (across + 1) / 2 * 2; // NV12: a row of both colours
    if (![self makeRoom:(int64_t)(isScreen ? across * 4 * down : across * down + half * ((down + 1) / 2)) in:to]) {
        return 0;
    }
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return 0;
    }
    int good = 0;
    uint8_t *base = isScreen ? CVPixelBufferGetBaseAddress(image) : NULL;
    if (isScreen && base != NULL) {
        size_t row = CVPixelBufferGetBytesPerRow(image);
        const vImage_Buffer from = {base + (size_t)y * row + (size_t)x * 4, (size_t)height, (size_t)width, row};
        const vImage_Buffer into = {to->data, down, across, across * 4};
        // Named for the order ARGB, but they go by place: blue, green, red, and what has no table stays.
        good = vImageTableLookUp_ARGB8888(&from, &into, toSrgb, toSrgb, toSrgb, NULL, kvImageNoFlags) == kvImageNoError;
    } else if (!isScreen) {
        const uint8_t *light = CVPixelBufferGetBaseAddressOfPlane(image, 0), *colour = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        size_t lightRow = CVPixelBufferGetBytesPerRowOfPlane(image, 0), colourRow = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        good = light != NULL && colour != NULL && lightRow >= across && colourRow >= half;
        uint8_t *at = to->data;
        for (size_t i = 0; good && i < down; i++, at += across) {
            memcpy(at, light + i * lightRow, across);
        }
        for (size_t i = 0; good && i < (down + 1) / 2; i++, at += half) {
            memcpy(at, colour + i * colourRow, half);
        }
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    return good;
}

- (int)copySound:(CMSampleBufferRef)sample to:(pion_ffmpeg_piece_t *)to describe:(pion_ffmpeg_raw_t *)p {
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    const AudioStreamBasicDescription *d = CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(sample));
    size_t size = block == NULL ? 0 : CMBlockBufferGetDataLength(block);
    if (d == NULL || size == 0 || size > 1 << 24) {
        return 0;
    }
    if (d->mFormatID != kAudioFormatLinearPCM || d->mBitsPerChannel != 16 || (d->mFormatFlags & kAudioFormatFlagIsSignedInteger) == 0 ||
        (d->mFormatFlags & kAudioFormatFlagIsBigEndian) != 0 || d->mChannelsPerFrame == 0 || !(d->mSampleRate >= 1) ||
        ((d->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0 && d->mChannelsPerFrame > 1)) {
        return [self breakWith:PION_FFMPEG_E_DEVICE_MODE]; // not what `openSound` asked for
    }
    p->kind = PION_FFMPEG_RAW_S16;
    p->sample_rate = (int32_t)lrint(d->mSampleRate);
    p->channels = (int32_t)d->mChannelsPerFrame;
    return [self makeRoom:(int64_t)size in:to] && CMBlockBufferCopyDataBytes(block, 0, size, to->data) == kCMBlockBufferNoErr;
}

- (void)captureOutput:(AVCaptureOutput *)o didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    (void)o;
    (void)connection;
    if (isStopping) {
        return;
    }
    // The session has a clock of its own, that of the sound card for one. The host's stands still while the machine sleeps
    // and `now_us` does not, so both are read anew each time.
    CMClockRef host = CMClockGetHostTimeClock(), clock = NULL;
    if (@available(macOS 12.3, *)) {
        clock = session.synchronizationClock;
    } else {
        clock = old_clock(session);
    }
    int64_t now = now_us();
    CMTime at = CMSampleBufferGetPresentationTimeStamp(sample);
    at = clock != NULL ? CMSyncConvertTime(at, clock, host) : at;
    double ago = CMTimeGetSeconds(CMTimeSubtract(CMClockGetTime(host), at));

    came_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        [self breakWith:-ENOMEM];
        return;
    }
    pion_ffmpeg_raw_t is = {.matrix = 2};
    if (isSound ? [self copySound:sample to:&c->piece describe:&is] : [self copyPicture:sample to:&c->piece describe:&is]) {
        c->piece.pts_us = isfinite(ago) && fabs(ago) < 3600 ? now - (int64_t)(ago * 1e6) - halfPicture : PION_FFMPEG_RAW_NO_TIME;
        c->piece.now_us = now;
        pthread_mutex_lock(&lock);
        if (raw.kind == 0) {
            raw = is;
        } else if (isSound ? raw.sample_rate != is.sample_rate || raw.channels != is.channels
                           : raw.width != is.width || raw.height != is.height || raw.kind != is.kind) {
            broken = broken == 0 ? PION_FFMPEG_RAW_GONE : broken; // it became another device, for all that follows
        }
        if (broken == 0) { // else the reader would take it for one of the size it knows
            if (last != NULL) {
                last->next = c;
            } else {
                first = c;
            }
            last = c;
            c = NULL;
            if (++count > (isSound ? MOST_SOUNDS : MOST_PICTURES)) { // the gap is seen, and counted, in the bridge
                c = first;
                first = c->next;
                count--;
            }
        }
        pthread_mutex_unlock(&lock);
    }
    if (c != NULL) {
        free(c->piece.data);
        free(c);
    }
}

// The rate of pictures, set to what is asked for. A format is chosen by its size only when one is asked for.
- (int32_t)setCamera:(const int64_t *)cells rate:(pion_ffmpeg_raw_t *)rate {
    int width = (int)cells[PION_FFMPEG_DCFG_WIDTH], height = (int)cells[PION_FFMPEG_DCFG_HEIGHT];
    double fps = (double)cells[PION_FFMPEG_DCFG_FPS] / (double)cells[PION_FFMPEG_DCFG_FPS_DEN];
    AVCaptureDeviceFormat *format = nil;
    AVFrameRateRange *range = nil;
    AVCaptureDeviceFormat *now = device.activeFormat;
    for (AVCaptureDeviceFormat *f in width > 0 ? device.formats : now != nil ? @[ now ] : @[]) {
        CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
        if (width > 0 && (d.width != width || d.height != height)) {
            continue;
        }
        for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) { // cameras say 30.00003
            if (format == nil || (fps > 0 && range == nil && r.minFrameRate - 0.01 <= fps && fps <= r.maxFrameRate + 0.01)) {
                format = f;
                range = fps > 0 && r.minFrameRate - 0.01 <= fps && fps <= r.maxFrameRate + 0.01 ? r : nil;
            }
        }
    }
    if (format == nil || (fps > 0 && range == nil)) {
        return PION_FFMPEG_E_DEVICE_MODE;
    }
    if (width > 0) {
        device.activeFormat = format;
    }
    if (fps > 0) {
        CMTime each = fabs(fps - range.maxFrameRate) <= 0.01   ? range.minFrameDuration
                      : fabs(fps - range.minFrameRate) <= 0.01 ? range.maxFrameDuration
                                                               : CMTimeMake(cells[PION_FFMPEG_DCFG_FPS_DEN], (int32_t)cells[PION_FFMPEG_DCFG_FPS]);
        device.activeVideoMinFrameDuration = each;
        device.activeVideoMaxFrameDuration = each;
        rate->rate_num = cells[PION_FFMPEG_DCFG_FPS];
        rate->rate_den = cells[PION_FFMPEG_DCFG_FPS_DEN];
    }
    return 0;
}

- (int32_t)openPictures:(const char *)name cells:(const int64_t *)cells rate:(pion_ffmpeg_raw_t *)rate {
    NSMutableDictionary *want = [NSMutableDictionary dictionary];
    AVCaptureInput *input = nil;
    if (device == nil) {
        unsigned long number = strtoul(name, NULL, 10);
        display = (CGDirectDisplayID)number;
        size_t width = 0, height = 0;
        if (number != display || !CGDisplayIsActive(display) || !size_of_screen(display, &width, &height)) {
            return -ENOENT;
        }
        AVCaptureScreenInput *screen = [[AVCaptureScreenInput alloc] initWithDisplayID:display];
        screen.minFrameDuration = CMTimeMake(cells[PION_FFMPEG_DCFG_FPS_DEN], (int32_t)cells[PION_FFMPEG_DCFG_FPS]);
        screen.capturesCursor = cells[PION_FFMPEG_DCFG_CURSOR] != 0;
        input = screen;
        rate->rate_num = cells[PION_FFMPEG_DCFG_FPS];
        rate->rate_den = cells[PION_FFMPEG_DCFG_FPS_DEN];
        halfPicture = llrint(5e5 * (double)rate->rate_den / (double)rate->rate_num);
        x = (int)cells[PION_FFMPEG_DCFG_X];
        y = (int)cells[PION_FFMPEG_DCFG_Y];
        w = cells[PION_FFMPEG_DCFG_WIDTH] > 0 ? (int)cells[PION_FFMPEG_DCFG_WIDTH] : (int)width;
        h = cells[PION_FFMPEG_DCFG_HEIGHT] > 0 ? (int)cells[PION_FFMPEG_DCFG_HEIGHT] : (int)height;
        if (x < 0 || y < 0 || (size_t)w > width || (size_t)h > height || (size_t)x > width - (size_t)w || (size_t)y > height - (size_t)h) {
            return PION_FFMPEG_E_DEVICE_MODE;
        }
        want[(__bridge NSString *)kCVPixelBufferWidthKey] = @(width); // the pixels that `list` told of, whatever the system would take
        want[(__bridge NSString *)kCVPixelBufferHeightKey] = @(height);
    } else {
        NSError *e = nil;
        input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&e];
        if (input == nil) {
            return -EIO;
        }
    }
    if (input == nil || ![session canAddInput:input]) {
        return -EIO;
    }
    [session addInput:input];
    want[(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey] = @(device == nil ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    AVCaptureVideoDataOutput *out = [[AVCaptureVideoDataOutput alloc] init];
    out.videoSettings = want;
    [out setSampleBufferDelegate:self queue:queue];
    output = out;
    return 0;
}

- (int32_t)openSound:(const int64_t *)cells {
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:NULL];
    if (input == nil || ![session canAddInput:input]) {
        return -EIO;
    }
    const AudioStreamBasicDescription *d = CMAudioFormatDescriptionGetStreamBasicDescription(device.activeFormat.formatDescription);
    int64_t rate = cells[PION_FFMPEG_DCFG_RATE], channels = cells[PION_FFMPEG_DCFG_CHANNELS];
    rate = rate > 0 ? rate : d != NULL && d->mSampleRate > 0 ? lrint(d->mSampleRate) : 48000;
    channels = channels > 0 ? channels : d != NULL && d->mChannelsPerFrame == 1 ? 1 : 2;
    if (channels > 2) {
        return PION_FFMPEG_E_DEVICE_MODE; // the system wants to know where each stands
    }
    [session addInput:input];
    AVCaptureAudioDataOutput *out = [[AVCaptureAudioDataOutput alloc] init];
    out.audioSettings = @{
        AVFormatIDKey : @(kAudioFormatLinearPCM),
        AVSampleRateKey : @((double)rate),
        AVNumberOfChannelsKey : @(channels),
        AVLinearPCMBitDepthKey : @16,
        AVLinearPCMIsFloatKey : @NO,
        AVLinearPCMIsBigEndianKey : @NO,
        AVLinearPCMIsNonInterleaved : @NO,
    };
    [out setSampleBufferDelegate:self queue:queue];
    output = out;
    return 0;
}

- (int32_t)start:(const char *)format id:(const char *)name cells:(const int64_t *)cells rate:(pion_ffmpeg_raw_t *)rate {
    isSound = strcmp(format, "mac-microphone") == 0;
    session = [[AVCaptureSession alloc] init];
    queue = dispatch_queue_create("pion_ffmpeg_devices", DISPATCH_QUEUE_SERIAL);
    if (strcmp(format, "mac-screen") != 0) {
        device = [AVCaptureDevice deviceWithUniqueID:@(name)];
        if (device == nil || ![device hasMediaType:isSound ? AVMediaTypeAudio : AVMediaTypeVideo]) {
            return -ENOENT;
        }
    }
    int32_t st = isSound ? [self openSound:cells] : [self openPictures:name cells:cells rate:rate];
    if (st != 0) {
        return st;
    }
    if (![session canAddOutput:output]) {
        return -EIO;
    }
    [session addOutput:output];
    int locked = 0;
    @try {
        if (!isSound && device != nil) { // until the session runs, or it sets the format back
            locked = [device lockForConfiguration:NULL];
            st = locked ? [self setCamera:cells rate:rate] : -EBUSY;
        }
        if (st == 0) {
            [session startRunning];
        }
        if (st == 0 && !isSound && device != nil && rate->rate_num == 0) {
            CMTime each = device.activeVideoMinFrameDuration;
            if (CMTIME_IS_NUMERIC(each) && each.value > 0) {
                rate->rate_num = each.timescale;
                rate->rate_den = each.value;
            }
        }
    } @finally { // `mac_open` catches what they throw, and the device is one for the whole program
        if (locked) {
            [device unlockForConfiguration];
        }
    }
    return st != 0 ? st : session.running ? 0 : -EIO;
}

- (int32_t)take:(pion_ffmpeg_piece_t *)piece {
    pthread_mutex_lock(&lock);
    came_t *c = first;
    int32_t st = c != NULL ? 0 : broken != 0 ? broken : PION_FFMPEG_RAW_LATER;
    if (c != NULL) {
        first = c->next;
        last = first == NULL ? NULL : last;
        count--;
    }
    pthread_mutex_unlock(&lock);
    if (c != NULL) {
        *piece = c->piece;
        free(c);
    }
    return st;
}

// The system's notifications come by way of a run loop, which a program may not have.
- (void)look {
    int64_t now = now_us();
    if (now - looked < LOOK_US) {
        return;
    }
    looked = now;
    if (device != nil ? !device.connected : !CGDisplayIsOnline(display)) {
        [self breakWith:PION_FFMPEG_RAW_GONE];
    }
}

- (int)hasSome:(pion_ffmpeg_raw_t *)to status:(int32_t *)st {
    pthread_mutex_lock(&lock);
    int some = first != NULL;
    *st = some ? 0 : broken;
    if (some) { // the rate is known already
        const int64_t num = to->rate_num, den = to->rate_den;
        *to = raw;
        to->rate_num = num;
        to->rate_den = den;
    }
    pthread_mutex_unlock(&lock);
    return some;
}

// The session is stopped last. It may hold a lock of its own meanwhile and wait for what `queue` is doing, and that asks
// the session for its clock. It may also throw, and by then nothing may use this object any more.
- (void)stop {
    isStopping = 1;
    if ([output isKindOfClass:AVCaptureVideoDataOutput.class]) {
        [(AVCaptureVideoDataOutput *)output setSampleBufferDelegate:nil queue:NULL];
    } else {
        [(AVCaptureAudioDataOutput *)output setSampleBufferDelegate:nil queue:NULL];
    }
    if (queue != nil) {
        dispatch_sync(queue, ^{
                      });
    }
    [session stopRunning];
}
@end

static void mac_close(void *device) {
    @autoreleasepool {
        PionCapture *c = CFBridgingRelease(device);
        @try {
            [c stop];
        } @catch (NSException *e) {
            (void)e;
        }
    }
}

static int32_t mac_open(const char *format, const char *name, const int64_t *cells, int (*is_over)(void *), void *opaque,
                        pion_ffmpeg_raw_t *raw, void **device) {
    raw->rate_num = 0;
    raw->rate_den = 1;
    @autoreleasepool {
        PionCapture *c = [[PionCapture alloc] init];
        int32_t st;
        @try {
            st = [c start:format id:name cells:cells rate:raw];
        } @catch (NSException *e) { // what AVFoundation says of a setting that the device does not have
            (void)e;
            st = PION_FFMPEG_E_DEVICE_MODE;
        }
        while (st == 0 && ![c hasSome:raw status:&st]) {
            [c look];
            if (is_over(opaque)) {
                st = PION_FFMPEG_E_BAD_HANDLE;
            }
            nanosleep(&(struct timespec){0, 2000000}, NULL);
        }
        if (st != 0) {
            mac_close((void *)CFBridgingRetain(c));
            return st == PION_FFMPEG_RAW_GONE ? PION_FFMPEG_E_DEVICE_GONE : st;
        }
        *device = (void *)CFBridgingRetain(c);
        return 0;
    }
}

static int32_t mac_read(void *device, pion_ffmpeg_piece_t *piece) {
    @autoreleasepool {
        PionCapture *c = (__bridge PionCapture *)device;
        [c look];
        return [c take:piece];
    }
}

const pion_ffmpeg_system_t pion_ffmpeg_mac = {
    sizeof(pion_ffmpeg_system_t), mac_open, mac_read, mac_close, sizeof(pion_ffmpeg_raw_t), sizeof(pion_ffmpeg_piece_t),
};
