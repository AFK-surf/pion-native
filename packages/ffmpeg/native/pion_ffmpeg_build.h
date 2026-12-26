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

// Said behind what a build of ours does not have, on the systems where another one can be had by one line: the system's own, or
// one of ours that has more (`elsewhere` in pion_ffmpeg.c knows what).
#if defined(PION_FFMPEG_BUILD) && ((defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32) || \
                                   (defined(__APPLE__) && TARGET_OS_OSX))
#define PION_FFMPEG_IN_TOML(name) \
    "write in the pion.toml of the program, on two lines: [link.dep.ffmpeg] and prebuilt = \"" name "\""
#define PION_FFMPEG_ELSEWHERE \
    ". It is one that this package brings along. To link the system's FFmpeg, which may have it, " PION_FFMPEG_IN_TOML("none")
#define PION_FFMPEG_WITH_TEXT ". The one called \"text\" that this package brings along too has it: " PION_FFMPEG_IN_TOML("text")
#define PION_FFMPEG_WITH_GPL \
    ". The one called \"gpl\" that this package brings along too has it, and whoever ships a program with that one has to put " \
    "the program under the GPL: " PION_FFMPEG_IN_TOML("gpl")
#define PION_FFMPEG_OR_X264 \
    ", or take x264, which takes them. It is in the FFmpeg called \"gpl\" that this package brings along too, and whoever ships a " \
    "program with that one has to put the program under the GPL: " PION_FFMPEG_IN_TOML("gpl")
#else
#define PION_FFMPEG_ELSEWHERE ""
#define PION_FFMPEG_WITH_TEXT ""
#define PION_FFMPEG_WITH_GPL ""
#define PION_FFMPEG_OR_X264 ""
#endif

// What `prebuilt = "text"` has beyond the default build, and beyond that one `prebuilt = "gpl"`: encoders, and those of FFmpeg's
// GPL filters that are allowed.
#define PION_FFMPEG_TEXT_HAS "ass", "drawtext", "subtitles"
#define PION_FFMPEG_GPL_HAS \
    "libx264", "libx264rgb", "libx265", "blackframe", "boxblur", "colormatrix", "cropdetect", "delogo", "eq", "fspp", "histeq", \
    "hqdn3d", "interlace", "kerndeint", "mcdeint", "mpdecimate", "mptestsrc", "owdenoise", "perspective", "phase", "pp7", "pullup", \
    "repeatfields", "sab", "smartblur", "spp", "stereo3d", "super2xsai", "tinterlace", "uspp", "vaguedenoiser"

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
