// Cards of NVIDIA. What this package brings along for Linux and Windows decodes, scales and encodes on them, and hardly any
// machine has one. FFmpeg finds that out by loading the driver, and where there is none it says so in its log, as an error; what
// it lists and what it takes when nobody names an encoder is the same on every machine. So nothing is asked of it before
// `has_nvidia` said yes. Where that says no, a build of ours lists, chooses, answers and prints what it would if it had none of
// this. A part of `pion_ffmpeg.c`, included once; tests in `pion_ffmpeg_nvidia_test.h`, with drivers that are played in
// `pion_ffmpeg_driver_test.c`, and with a card that breaks in `pion_ffmpeg_cuda_test.c`.
#ifndef PION_FFMPEG_NVIDIA_H
#define PION_FFMPEG_NVIDIA_H

// Whether this is compiled for a build of `bundled/`. The system's FFmpeg stays as its `ffmpeg` command has it: there an encoder
// is one that the build has, whether the machine can use it or not.
#if defined(PION_FFMPEG_BUILD)
enum { IS_OURS = 1 };
#else
enum { IS_OURS = 0 };
#endif

// The oldest driver that the headers of `bundled/sources.tsv` (`ffnvcodec`) can do with, as their README says.
#if defined(_WIN32)
#define NVIDIA_DRIVER "522.25"
#else
#define NVIDIA_DRIVER "520.56.06"
#endif

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
#if defined(_WIN32)
#define CUDA_CALL WINAPI
#else
#define CUDA_CALL
#endif

// Loads the driver, as FFmpeg does it, and asks it for its cards. It stays loaded: FFmpeg then gets the same one.
static int find_nvidia(void) {
    int(CUDA_CALL * init)(unsigned int) = NULL;
    int(CUDA_CALL * count)(int *) = NULL;
    int n = 0;
#if defined(_WIN32)
    HMODULE driver = LoadLibraryExA("nvcuda.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); // never one that lies beside a program
    FARPROC first = driver != NULL ? GetProcAddress(driver, "cuInit") : NULL;
    FARPROC second = driver != NULL ? GetProcAddress(driver, "cuDeviceGetCount") : NULL;
#else
    void *driver = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    void *first = driver != NULL ? dlsym(driver, "cuInit") : NULL;
    void *second = driver != NULL ? dlsym(driver, "cuDeviceGetCount") : NULL;
#endif
    memcpy(&init, &first, sizeof(init));
    memcpy(&count, &second, sizeof(count));
    return init != NULL && count != NULL && init(0) == 0 && count(&n) == 0 && n > 0;
}
#else
static int find_nvidia(void) { return 0; }
#endif

// Whether this machine has a card of NVIDIA, and its driver. Prints nothing. The answer stays the same for the life of the
// process, as it does for the driver itself.
static int has_nvidia(void) {
    static _Atomic int known; // 0: not asked yet, 1: no, 2: yes
    int now = known;
    if (now == 0) { // two threads that ask at the same time hear the same
        now = known = find_nvidia() ? 2 : 1;
    }
    return now == 2;
}

// The `i`th way in which a device decodes for `codec`. A build of ours has cards of NVIDIA behind all others: what decoded before
// these builds could use one still does, and the second card of a laptop sleeps on. In the system's FFmpeg the order is FFmpeg's.
static const AVCodecHWConfig *nth_device(const AVCodec *codec, int i) {
    const AVCodecHWConfig *hw;
    for (int round = 0; round <= IS_OURS; round++) {
        for (int k = 0; (hw = avcodec_get_hw_config(codec, k)) != NULL; k++) {
            if ((!IS_OURS || (hw->device_type == AV_HWDEVICE_TYPE_CUDA) == round) && i-- == 0) {
                return hw;
            }
        }
    }
    return NULL;
}

// Whether `codec` is one of theirs in a build of ours, and there is no card: then it counts as one that the build has not got.
static int lacks_card(const AVCodec *codec) { return IS_OURS && codec != NULL && is_nvenc(codec->name) && !has_nvidia(); }

// Who else encodes that codec here, without a card and by its name, as the end of a sentence.
typedef struct or_else {
    char s[320];
} or_else_t;

static or_else_t or_else(enum AVCodecID id) {
    static const char *const CAN[] = {"libx264", "libopenh264", "libx265", "libsvtav1"};
    or_else_t o = {""};
    for (size_t i = 0; i < sizeof(CAN) / sizeof(CAN[0]); i++) {
        const AVCodec *codec = avcodec_find_encoder_by_name(CAN[i]);
        if (codec != NULL && codec->id == id) {
            snprintf(o.s, sizeof(o.s), ". %s needs no card", codec->name);
            return o;
        }
    }
    if (id == AV_CODEC_ID_HEVC && elsewhere("libx265")[0] != 0) {
        snprintf(o.s, sizeof(o.s), ". libx265 needs no card%s", elsewhere("libx265"));
    }
    return o;
}

// Why an encoder of theirs is not to be had on a machine without a card: for `no_encoder` and `refused_by_card`.
#define NO_CARD "%s encodes on a card of NVIDIA, and this machine has none, or not its driver%s"

// Why one of theirs did not open. FFmpeg goes through all cards, says of each what it lacks, and in the end only that there is
// none. `why_hear` keeps the first of that.
static int32_t refused_by_card(const AVCodec *codec, int rc) {
    or_else_t other = or_else(codec->id);
    char said[160];
    av_strlcpy(said, t_why.text, sizeof(said));
    if (!has_nvidia()) {
        return why_says(status_of(rc), NO_CARD, codec->name, other.s);
    }
    if (strstr(said, "Cannot load ") != NULL) {
#if defined(_WIN32)
        const char *gets = "";
#else
        const char *gets = ". A container gets it with NVIDIA_DRIVER_CAPABILITIES=compute,video,utility";
#endif
        return why_says(status_of(rc), "the driver of NVIDIA on this machine lacks the part that encodes (%s)%s%s", said, gets, other.s);
    }
    if (strstr(said, "API version") != NULL) {
        return why_says(status_of(rc), "the driver of NVIDIA on this machine is too old for %s%s%s", codec->name,
                        IS_OURS ? ": it takes " NVIDIA_DRIVER " or newer" : "", other.s);
    }
    // What a full card says depends on its driver.
    if (strstr(said, "Session") != NULL && (strstr(said, "out of memory") != NULL || strstr(said, "client key") != NULL)) {
        return why_says(status_of(rc), "the card of NVIDIA takes no more films now (%s). Many take only a few at once, of all programs "
                        "together%s", said, other.s);
    }
    if (strstr(said, "Session") != NULL && (strstr(said, "no encode device") != NULL || strstr(said, "unsupported device") != NULL)) {
        return why_says(status_of(rc), "the card of NVIDIA in this machine encodes nothing at all (%s)%s", said, other.s);
    }
    if (strstr(said, " exceed") != NULL || strstr(said, "not supported") != NULL) {
        return why_says(status_of(rc), "the card of NVIDIA does not encode this (%s)%s", said, other.s);
    }
    return status_of(rc);
}

// Whether `codec` opens here at all, for small pictures of `format`. An encoder of the system or of a card tells no other way.
static int opens_small(const AVCodec *codec, enum AVPixelFormat format) {
    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (c == NULL) {
        return 0;
    }
    c->width = 640;
    c->height = 480;
    c->pix_fmt = format;
    c->time_base = (AVRational){1, 25};
    c->framerate = (AVRational){25, 1};
    c->bit_rate = 1000000;
    int rc = avcodec_open2(c, codec, NULL);
    avcodec_free_context(&c);
    return rc >= 0;
}

// Whether a card encodes with `codec` here, one of theirs. It may be too old for that codec, its driver too old, or a container
// may have been given the card without the part that encodes. A yes is kept, since it takes a while to find out. A no is not: all
// places of a card may be taken just now.
static int nvenc_works(const AVCodec *codec) {
    static _Atomic int known; // a bit for each that does
    int bit = codec->id == AV_CODEC_ID_H264 ? 1 : codec->id == AV_CODEC_ID_HEVC ? 2 : 4;
    if (!has_nvidia() || begin() != 0) { // FFmpeg may never have been told yet to keep quiet
        return 0;
    }
    if ((known & bit) == 0 && opens_small(codec, AV_PIX_FMT_NV12)) {
        known |= bit;
    }
    return (known & bit) != 0;
}

// Whether `codec` lists formats of 10 bits and refuses them. FFmpeg lists the same ones for every card, and H.264 of 10 bits is
// made by the newest alone, through an FFmpeg that has a word for it. A card that takes no 8 bits either has told nothing.
static int is_shallow(const AVCodec *codec) {
    static _Atomic int known; // 0: not found out yet, 1: no, 2: yes
    if (strcmp(codec->name, "h264_nvenc") != 0) {
        return 0;
    }
    int now = known;
    if (now == 0) {
        now = av_opt_find((void *)&codec->priv_class, "high10", "profile", 0, AV_OPT_SEARCH_FAKE_OBJ) == NULL ? 2
              : opens_small(codec, AV_PIX_FMT_P010)                                                           ? 1
              : opens_small(codec, AV_PIX_FMT_NV12)                                                           ? 2
                                                                                                              : 0;
        if (now != 0) { // another thread may have found it out meanwhile, with a card that was not full
            known = now;
        }
    }
    return now == 2;
}

#endif
