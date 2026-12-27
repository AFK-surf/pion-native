// A driver of NVIDIA for `pion_ffmpeg_driver_test.c`. It has every function that FFmpeg looks for, and a card that does nothing.
// What is wrong with it says PION_FFMPEG_FAKE_DRIVER in the environment:
//   absent    the driver finds no card
//   old       the driver is older than any FFmpeg takes, 7.1 where it wants 8.1 or more
//   blind     the card has nothing that encodes, as a GeForce GT 1030
//   full      no place left for one more film; "key" is the same in the words of newer drivers
//   first     the card decodes nothing and encodes only H.264, up to 4096 either way
//   liar      the card says that it decodes, and then does not
// FFmpeg loads three files by their names, so this is compiled three times, each with the name of one:
//   cc -shared -fPIC -Wl,-soname,libcuda.so.1 pion_ffmpeg_driver_fake.c -o DIR/libcuda.so.1
//   cc -shared -fPIC -Wl,-soname,libnvcuvid.so.1 pion_ffmpeg_driver_fake.c -o DIR/libnvcuvid.so.1
//   cc -shared -fPIC -Wl,-soname,libnvidia-encode.so.1 pion_ffmpeg_driver_fake.c -o DIR/libnvidia-encode.so.1
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*any_t)(void);
enum { NO_CARD = 100, UNKNOWN = 999 };                                               // of CUDA
enum { UNSUPPORTED_DEVICE = 2, OUT_OF_MEMORY = 10, GENERIC = 20, CLIENT_KEY = 21 }; // of NVENC

static int g_opened; // how often a context was made: `fake_contexts`

static int is(const char *what) {
    const char *said = getenv("PION_FFMPEG_FAKE_DRIVER");
    return said != NULL && strcmp(said, what) == 0;
}

int fake_contexts(void);
int fake_contexts(void) { return g_opened; }

#define FAILS(name)                                                                                                    \
    int name(void);                                                                                                    \
    int name(void) { return UNKNOWN; }
#define WORKS(name)                                                                                                    \
    int name(void);                                                                                                    \
    int name(void) { return 0; }
#define DOES(name, ...)                                                                                                \
    int name(__VA_ARGS__);                                                                                             \
    int name(__VA_ARGS__)

// CUDA. All that these tests come to is a context, and how pictures would have to lie.
DOES(cuInit, unsigned int flags) { return flags != 0 ? UNKNOWN : is("absent") ? NO_CARD : 0; }
DOES(cuDriverGetVersion, int *v) { return *v = 11080, 0; }
DOES(cuDeviceGetCount, int *n) { return *n = 1, 0; }
DOES(cuDeviceGet, int *device, int i) { return *device = i, i == 0 ? 0 : UNKNOWN; }
DOES(cuDeviceGetName, char *name, int cap, int device) { return snprintf(name, (size_t)cap, "a card that is none, %d", device) > 0 ? 0 : UNKNOWN; }
DOES(cuDeviceComputeCapability, int *major, int *minor, int device) { return *major = 6, *minor = 1, device; }
DOES(cuDeviceGetAttribute, int *value, int which, int device) { return *value = which == 14 ? 256 : 0, device; } // 14: how a texture lies
DOES(cuCtxCreate_v2, void **context, unsigned int flags, int device) { return *context = &g_opened, g_opened++, (void)flags, device; }
DOES(cuCtxPopCurrent_v2, void **context) { return *context = &g_opened, 0; }
DOES(cuGetErrorName, int error, const char **name) { return *name = error == NO_CARD ? "CUDA_ERROR_NO_DEVICE" : "CUDA_ERROR_UNKNOWN", 0; }
DOES(cuGetErrorString, int error, const char **text) { return *text = error == NO_CARD ? "no card" : "played", 0; }
WORKS(cuCtxPushCurrent_v2)
WORKS(cuCtxDestroy_v2)
WORKS(cuCtxSynchronize)
FAILS(cuArray3DCreate_v2)
FAILS(cuArray3DGetDescriptor_v2)
FAILS(cuArrayCreate_v2)
FAILS(cuArrayDestroy)
FAILS(cuCtxGetCurrent)
FAILS(cuCtxGetDevice)
FAILS(cuCtxGetStreamPriorityRange)
FAILS(cuCtxSetLimit)
FAILS(cuDeviceGetUuid)
FAILS(cuDevicePrimaryCtxGetState)
FAILS(cuDevicePrimaryCtxRelease)
FAILS(cuDevicePrimaryCtxReset)
FAILS(cuDevicePrimaryCtxRetain)
FAILS(cuDevicePrimaryCtxSetFlags)
FAILS(cuEventCreate)
FAILS(cuEventDestroy_v2)
FAILS(cuEventQuery)
FAILS(cuEventRecord)
FAILS(cuEventSynchronize)
FAILS(cuGLGetDevices_v2)
FAILS(cuGraphicsGLRegisterImage)
FAILS(cuGraphicsMapResources)
FAILS(cuGraphicsResourceGetMappedPointer_v2)
FAILS(cuGraphicsSubResourceGetMappedArray)
FAILS(cuGraphicsUnmapResources)
FAILS(cuGraphicsUnregisterResource)
FAILS(cuLaunchHostFunc)
FAILS(cuLaunchKernel)
FAILS(cuLinkAddData)
FAILS(cuLinkComplete)
FAILS(cuLinkCreate)
FAILS(cuLinkDestroy)
FAILS(cuMemAllocAsync)
FAILS(cuMemAllocManaged)
FAILS(cuMemAllocPitch_v2)
FAILS(cuMemAlloc_v2)
FAILS(cuMemFreeAsync)
FAILS(cuMemFreeHost)
FAILS(cuMemFree_v2)
FAILS(cuMemHostAlloc)
FAILS(cuMemcpy)
FAILS(cuMemcpy2DAsync_v2)
FAILS(cuMemcpy2D_v2)
FAILS(cuMemcpyAsync)
FAILS(cuMemcpyDtoDAsync_v2)
FAILS(cuMemcpyDtoD_v2)
FAILS(cuMemcpyDtoHAsync_v2)
FAILS(cuMemcpyDtoH_v2)
FAILS(cuMemcpyHtoDAsync_v2)
FAILS(cuMemcpyHtoD_v2)
FAILS(cuMemsetD16Async)
FAILS(cuMemsetD2D16Async)
FAILS(cuMemsetD2D32Async)
FAILS(cuMemsetD2D8Async)
FAILS(cuMemsetD32Async)
FAILS(cuMemsetD8Async)
FAILS(cuModuleGetFunction)
FAILS(cuModuleGetGlobal)
FAILS(cuModuleLoadData)
FAILS(cuModuleUnload)
FAILS(cuStreamAddCallback)
FAILS(cuStreamCreate)
FAILS(cuStreamCreateWithPriority)
FAILS(cuStreamDestroy_v2)
FAILS(cuStreamQuery)
FAILS(cuStreamSynchronize)
FAILS(cuStreamWaitEvent)
FAILS(cuTexObjectCreate)
FAILS(cuTexObjectDestroy)

// Decoding: whoever asks whether it can be done hears no, or yes from the liar.
typedef struct caps { // CUVIDDECODECAPS
    int codec, chroma;
    unsigned int depth, reserved[3];
    unsigned char is_supported, decoders;
    unsigned short formats;
    unsigned int most_w, most_h, most_blocks;
    unsigned short least_w, least_h;
} caps_t;

DOES(cuvidGetDecoderCaps, caps_t *caps) {
    caps->is_supported = is("liar");
    caps->decoders = 1;
    caps->formats = 1;
    caps->most_w = caps->most_h = 4096;
    caps->most_blocks = 65536;
    caps->least_w = caps->least_h = 48;
    return 0;
}
WORKS(cuvidCtxLock)
WORKS(cuvidCtxLockCreate)
WORKS(cuvidCtxLockDestroy)
WORKS(cuvidCtxUnlock)
WORKS(cuvidDestroyDecoder)
FAILS(cuvidCreateDecoder)
FAILS(cuvidCreateVideoParser)
FAILS(cuvidCreateVideoSource)
FAILS(cuvidCreateVideoSourceW)
FAILS(cuvidDecodePicture)
FAILS(cuvidDestroyVideoParser)
FAILS(cuvidDestroyVideoSource)
FAILS(cuvidGetDecodeStatus)
FAILS(cuvidGetSourceAudioFormat)
FAILS(cuvidGetSourceVideoFormat)
FAILS(cuvidGetVideoSourceState)
FAILS(cuvidMapVideoFrame)
FAILS(cuvidMapVideoFrame64)
FAILS(cuvidParseVideoData)
FAILS(cuvidReconfigureDecoder)
FAILS(cuvidSetVideoSourceState)
FAILS(cuvidUnmapVideoFrame)
FAILS(cuvidUnmapVideoFrame64)

// Encoding: a session opens where there is a place, and says what it can do.
typedef struct guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
} guid_t;
static const guid_t H264 = {0x6bc82762, 0x4e63, 0x4ca4, {0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf}};

static int open_session(void *params, void **session) {
    (void)params;
    *session = &g_opened;
    return is("blind") ? UNSUPPORTED_DEVICE : is("full") ? OUT_OF_MEMORY : is("key") ? CLIENT_KEY : 0;
}
static int count_codecs(void *session, uint32_t *n) { return *n = 1, session == NULL; }
static int list_codecs(void *session, guid_t *list, uint32_t cap, uint32_t *n) {
    list[0] = H264;
    return *n = 1, session == NULL || cap < 1;
}
static int say_cap(void *session, guid_t codec, void *params, int *value) {
    (void)codec;
    (void)params;
    return *value = 4096, session == NULL; // for a number as for a yes
}
static int close_session(void *session) { return session == NULL; }
static const char *last_error(void *session) { return session == NULL ? "" : "played"; }
static int no(void) { return GENERIC; }

DOES(NvEncodeAPIGetMaxSupportedVersion, uint32_t *version) {
    return *version = is("old") ? 7 << 4 | 1 : 13 << 4 | 15, 0; // as many as any header asks for
}
DOES(NvEncodeAPICreateInstance, void *list) {
    enum { COUNT_CODECS = 1, LIST_CODECS = 4, SAY_CAP = 7, CLOSE = 27, OPEN = 29, LAST_ERROR = 37, ALL = 43 }; // as in NV_ENCODE_API_FUNCTION_LIST
    any_t call[ALL];
    for (int i = 0; i < ALL; i++) {
        call[i] = (any_t)no;
    }
    call[COUNT_CODECS] = (any_t)count_codecs;
    call[LIST_CODECS] = (any_t)list_codecs;
    call[SAY_CAP] = (any_t)say_cap;
    call[CLOSE] = (any_t)close_session;
    call[OPEN] = (any_t)open_session;
    call[LAST_ERROR] = (any_t)last_error;
    memcpy((char *)list + 2 * sizeof(uint32_t), call, sizeof(call));
    return 0;
}
