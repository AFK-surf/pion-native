// Which FFmpeg this is compiled for: a build of `bundled/`, whose headers come with `pion_ffmpeg_bundled.h`, or another,
// as a rule the system's. For the bridge and for packages/ffmpeg_devices.
#ifndef PION_FFMPEG_BUILD_H
#define PION_FFMPEG_BUILD_H

#if defined(__has_include)
#if __has_include(<pion_ffmpeg_bundled.h>)
#include <pion_ffmpeg_bundled.h> // PION_FFMPEG_BUILD
#endif
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

// Said behind what a build of ours does not have, where the system may have an FFmpeg that does.
#if defined(PION_FFMPEG_BUILD) && ((defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32) || \
                                   (defined(__APPLE__) && TARGET_OS_OSX))
#define PION_FFMPEG_IN_TOML "write in the pion.toml of the program, on two lines: [link.dep.ffmpeg] and prebuilt = \"none\""
#define PION_FFMPEG_ELSEWHERE \
    ". It is the one this package brings along. To link the system's FFmpeg, which may have it, " PION_FFMPEG_IN_TOML
#define PION_FFMPEG_OR_X264 ", or link the system's FFmpeg, whose x264 takes them: " PION_FFMPEG_IN_TOML
#else
#define PION_FFMPEG_ELSEWHERE ""
#define PION_FFMPEG_OR_X264 ""
#endif

// Two FFmpegs in one program would hand each other structures of different layouts. The bridge defines one of these two
// functions, by what it was compiled for, and packages/ffmpeg_devices calls the one of its own FFmpeg. When the two differ
// the linker finds no such function. All it shows is the name, so that says what to write in the program's pion.toml.
#if defined(PION_FFMPEG_BUILD)
#define PION_FFMPEG_SAME_BUILD ERROR_two_ffmpegs_write__link_dep_ffmpeg_devices__prebuilt_none
#else
#define PION_FFMPEG_SAME_BUILD ERROR_two_ffmpegs_write__link_dep_ffmpeg__prebuilt_none
#endif
void PION_FFMPEG_SAME_BUILD(void);

#endif
