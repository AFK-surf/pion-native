#ifndef PION_NATIVE_FFMPEG_WEB_H
#define PION_NATIVE_FFMPEG_WEB_H

#include "pion_ffmpeg.h"

// What the browser build adds to the bridge of `../../native`: a transcoding job whose video may be
// decoded and encoded outside FFmpeg (WebCodecs). FFmpeg always reads and writes the container, runs
// the filters and does the sound. Jobs share the handle table, locks and statuses of the bridge.
//
//   packets --> [decoder or caller] --> video filters --> [encoder or caller] --> packets --> file
//
// The exported functions, read by build.sh:
// export: pion_ffmpeg_version pion_ffmpeg_license pion_ffmpeg_strerror pion_ffmpeg_free
// export: pion_ffmpeg_set_log_level pion_ffmpeg_reader_open pion_ffmpeg_web_reader_open_fast pion_ffmpeg_reader_close pion_ffmpeg_reader_info
// export: pion_ffmpeg_reader_stream pion_ffmpeg_web_reader_sound pion_ffmpeg_web_reader_times pion_ffmpeg_web_reader_edits
// export: pion_ffmpeg_web_reader_seek_video pion_ffmpeg_web_reader_video
// export: pion_ffmpeg_web_reader_cut pion_ffmpeg_web_reader_next_to pion_ffmpeg_web_reader_bytes pion_ffmpeg_web_reader_keyframe_bytes pion_ffmpeg_web_sound_plan
// export: pion_ffmpeg_web_reader_config pion_ffmpeg_web_reader_scan pion_ffmpeg_web_job_open pion_ffmpeg_web_job_restart
// export: pion_ffmpeg_web_job_step pion_ffmpeg_web_job_cut pion_ffmpeg_web_job_hurry pion_ffmpeg_web_job_views pion_ffmpeg_web_job_waiting
// export: pion_ffmpeg_web_job_hide pion_ffmpeg_web_job_pass pion_ffmpeg_web_job_after
// export: pion_ffmpeg_web_job_frame pion_ffmpeg_web_job_push pion_ffmpeg_web_job_push_end
// export: pion_ffmpeg_web_job_pull pion_ffmpeg_web_job_pull_sound pion_ffmpeg_web_job_push_sound pion_ffmpeg_web_job_packet
// export: pion_ffmpeg_web_job_audio_packet
// export: pion_ffmpeg_web_job_overlay pion_ffmpeg_web_job_copy_window pion_ffmpeg_web_job_copy_windows pion_ffmpeg_web_job_patch_audio_limit pion_ffmpeg_web_job_bridge_packet
// export: pion_ffmpeg_web_job_video_frames pion_ffmpeg_web_job_sound_copied pion_ffmpeg_web_job_join pion_ffmpeg_web_job_cover
// export: pion_ffmpeg_web_job_position pion_ffmpeg_web_job_finish pion_ffmpeg_web_job_close
// export: pion_ffmpeg_web_gif_open pion_ffmpeg_web_gif_push pion_ffmpeg_web_gif_colours pion_ffmpeg_web_gif_finish
// export: pion_ffmpeg_web_gif_close
// export: pion_ffmpeg_web_ran_out pion_ffmpeg_web_last_why

// Same as `pion_ffmpeg_reader_open`, except on MPEG-TS video streams are probed with `skip_frame=all`.
// When `need_video_meta` is non-zero, fills decoder-derived H.264/HEVC codecpar fields from the SPS
// in `extradata` and falls back to a full decode probe if any known video stream cannot be filled.
int64_t pion_ffmpeg_web_reader_open_fast(const char *path, int64_t path_len, const int64_t *cfg, int32_t need_video_meta);

// Whether FFmpeg was refused memory since this was asked last. If so during a call, what that call gives cannot be
// relied on, whatever its status says.
int32_t pion_ffmpeg_web_ran_out(void);
// Specific reason string for the last bridge failure, if one was recorded (0 = none, use pion_ffmpeg_strerror).
int32_t pion_ffmpeg_web_last_why(char *out, int32_t cap);

// The configuration record of stream `index` (`avcC`, `hvcC`, ...) into `*out`, freed with
// pion_ffmpeg_free. info[13]: profile, level, bits per sample (each -1 = unknown), AVColorPrimaries and
// AVColorTransferCharacteristic (2 = unknown), 1 when the duration of the input is only a guess from its size
// and bit rate, the AVColorSpace that the file or its pictures name (2 = neither does, -1 = FFmpeg cannot tell, as it
// has no decoder for them), 1 when they say that they use the full range of numbers, from when on (us, from the start
// of the input) the file has no longer all that the index of an MP4 or MOV file names (PION_FFMPEG_UNKNOWN: it has), and
// when the last packet ends that FFmpeg's index of the stream has (us, likewise; PION_FFMPEG_UNKNOWN: it has none),
// 1 if an edit list plays several ranges of a video track, 1 if the index has or may still add packets for decoding only,
// and 1 if a browser can decode each of those ranges by itself, or all of the track where there is one, with this record alone.
// Returns the length of the record; 0 = the stream has none.
int64_t pion_ffmpeg_web_reader_config(int64_t reader, int32_t index, uint8_t **out, int64_t *info);

// For files that do not say how long they are: reads some packets on without decoding them and gives in
// `*until_us` when the last of them ends, from the start of the input (PION_FFMPEG_UNKNOWN: none says a time). 1: there is more, 0: this was the end.
int32_t pion_ffmpeg_web_reader_scan(int64_t reader, int64_t *until_us);

// Whether the pictures of stream `index` can be cut `at_us` (from the start of the input) without encoding them anew.
// `edge`: 0 = the end of a part, 1 = the start of the first part, 2 = of any later one.
// For PION_FFMPEG_CUT_NO, info[0] and info[1] give the nearest times before and after `at_us` where a cut would do (PION_FFMPEG_UNKNOWN: none).
// info[2] is when the first picture is decoded of what begins at `at_us`, or, for PION_FFMPEG_CUT_NO, at the later of the two for a start and
// at the earlier one for an end (PION_FFMPEG_UNKNOWN: nothing begins there), and info[3] where in the file it lies (PION_FFMPEG_UNKNOWN: also
// where the container does not tell).
#define PION_FFMPEG_CUT_OK     0
#define PION_FFMPEG_CUT_NO     1
#define PION_FFMPEG_CUT_HIDDEN 2 // an edit list hides pictures before the start; copying would show them
#define PION_FFMPEG_CUT_LATE   3 // no picture yet by then
#define PION_FFMPEG_CUT_TIMES  4 // packets without times, or out of order
#define PION_FFMPEG_E_FRAME_COUNT (-10103) // output video frame count did not match input
int32_t pion_ffmpeg_web_reader_cut(int64_t reader, int32_t index, int64_t at_us, int32_t edge, int64_t *info);

// The presentation times, in microseconds, in an MP4 index. Returns their count or zero without a complete table.
// Free the array with pion_ffmpeg_free.
int32_t pion_ffmpeg_web_reader_times(int64_t reader, int32_t index, double **out);

// MP4 video ranges in presentation order, only for more than one range.
// Per range: start, previous first, first, previous until (us, NaN if held to the end).
// When there are ranges, rate[0..1] holds the old FPS numerator and denominator, or two zeros.
// Free the table with pion_ffmpeg_free.
int32_t pion_ffmpeg_web_reader_edits(int64_t reader, int32_t index, double **out, int64_t *rate);

// The times of the last picture of video stream `index` before `at_us` and of the first one from then on into info[0..1]
// (PION_FFMPEG_UNKNOWN: there is none). 1, or 0 where that cannot be told from what lies near. A film that begins in the middle of a group
// begins with its first key picture here, since nobody can make those before.
// Pass 20 cells. info[2] gives how many of the latest times follow (at most 17). Seek with n = -1. To go on to a nearby cut,
// give that many times in info[3..] with their count n > 0, or n = 0 on a reader just opened.
int32_t pion_ffmpeg_web_reader_next_to(int64_t reader, int32_t index, int64_t at_us, int32_t n, int64_t *info);

// How many bytes at most an MP4 gets by what is decoded of stream `index` from `start_us` until `end_us`, by the index of the file, or -1 where that
// does not have all packets. When a picture is shown an index does not tell: `reader_cut` does (info[2]).
int64_t pion_ffmpeg_web_reader_bytes(int64_t reader, int32_t index, int64_t start_us, int64_t end_us);

// Byte size of a keyframe of stream `index` near `at_us` (max of nearest keyframe at/before and after `at_us`)
// from the container's packet index, or -1 when the container does not expose per-packet sizes.
int64_t pion_ffmpeg_web_reader_keyframe_bytes(int64_t reader, int32_t index, int64_t at_us);

// Whether copying the sound of `n_runs` runs across `n_readers` open readers will succeed under COPY_ALL (`whole != 0`)
// or COPY_PARTS AAC-LC smart-cut (`whole == 0`), using the exact same rules as `smart_init`, `copy_audio`,
// `smart_close_left_tail`, and `smart_finish_run`. `runs` holds `n_runs * 3` int64_t values: `{ reader_idx, start_us, end_us }`.
// `byte_budget` caps unindexed interior reads before jumping directly to the run tail (`< 0`: default 16 MiB).
// `places` (`{ run, from, until }`, `n_places` of them in the order of the runs): stretches of a file, in bytes, that the caller counts whole for the
// pictures of a run. `bytes`: what the sound adds to the file at most, with what is encoded all the same where a run begins, meets the next one or ends,
// but without what lies in one of `places`.
// Returns 1 if sound copy will succeed, 0 if sound must be re-encoded, or < 0 on bad args / OOM.
int32_t pion_ffmpeg_web_sound_plan(const int64_t *readers, int32_t n_readers, const int64_t *runs, int32_t n_runs,
                                   int32_t whole, int64_t byte_budget, const int64_t *places, int32_t n_places, int64_t *bytes);

// The next sound of a reader, as pion_ffmpeg_reader_next gives it, but a damaged packet is left out where that one
// fails. PION_FFMPEG_E_NO_STREAM: the input has none, or the reader was opened without.
int64_t pion_ffmpeg_web_reader_sound(int64_t reader, uint8_t **out, int64_t *info);

// Seeks a reader's video stream to a keyframe at or before `at_us` (us from input start) and flushes its decoder.
int32_t pion_ffmpeg_web_reader_seek_video(int64_t reader, int64_t at_us);

// Decodes the next raw yuv420p/yuvj420p video frame in stored orientation without filtering or colour conversion.
// Stops reading packets and flushes when reaching a clean keyframe at or past `cut_end_us - CUT_NEAR_US` or when
// decode timestamp exceeds `stop_us` (pass < 0 to disable either bound).
// Returns 1 with info[10] = { data[0], linesize[0], data[1], linesize[1], data[2], linesize[2], width, height,
// pts_us, dur_us } (valid until next call), 0 at end, or < 0 on error.
int32_t pion_ffmpeg_web_reader_video(int64_t reader, int64_t cut_end_us, int64_t stop_us, int64_t *info);

// Job configuration cells.
#define PION_FFMPEG_JCFG_DECODE    0 // 1: the caller decodes the video, 0: FFmpeg
#define PION_FFMPEG_JCFG_ENCODE    1 // bits 0..1: 1 caller encodes (default matrix), 2 BT.601, 3 BT.709, 0 FFmpeg; bit 2: PION_FFMPEG_ENCODE_DRAWN
#define PION_FFMPEG_JCFG_VIDEO     2 // take the video / the sound, where the input has them
#define PION_FFMPEG_JCFG_AUDIO     3
#define PION_FFMPEG_JCFG_WIDTH     4 // of the output; the video filters must end in this size
#define PION_FFMPEG_JCFG_HEIGHT    5
#define PION_FFMPEG_JCFG_FPS_NUM   6 // of the output; the video filters must end in this rate
#define PION_FFMPEG_JCFG_FPS_DEN   7
#define PION_FFMPEG_JCFG_VBITRATE  8
#define PION_FFMPEG_JCFG_ABITRATE  9
#define PION_FFMPEG_JCFG_THREADS   10
#define PION_FFMPEG_JCFG_COPY      11 // 0: encode, 1: copy pictures (re-encode sound), 2: copy both (whole file), 3: copy pictures + smart-cut AAC sound
#define PION_FFMPEG_JCFG_INPUTS    12 // 0: one input as it is; else how many are joined, see job_open
#define PION_FFMPEG_JCFG_MIX           13 // 1: the output has sound, whether the input has any or not, and the caller gives it (allowed with COPY_PICTURES, not COPY_ALL/COPY_PARTS)
#define PION_FFMPEG_JCFG_CUT_SHORT     14 // 1: the one input is known to lack its end, as PION_FFMPEG_INPUT_CUT_SHORT for joined ones
#define PION_FFMPEG_JCFG_ENCODE_AUDIO  15 // 1: the caller encodes the output sound as raw 48 kHz stereo AAC-LC packets via job_audio_packet
#define PION_FFMPEG_JCFG_AUDIO_PADDING 16 // initial encoder priming samples (in 48 kHz ticks) when JCFG_ENCODE_AUDIO is 1
#define PION_FFMPEG_JCFG_CELLS         17

#define PION_FFMPEG_ENCODE_DRAWN         4 // bit flag in JCFG_ENCODE: caller draws video frames on GPU outside FFmpeg filters
#define PION_FFMPEG_JOB_COPY_PICTURES    1
#define PION_FFMPEG_JOB_COPY_ALL         2
#define PION_FFMPEG_JOB_COPY_PARTS       3
#define PION_FFMPEG_JOB_COPY_SMART_VIDEO 4 // bit flag combinable with COPY_PICTURES or COPY_PARTS for H.264/HEVC non-keyframe GOP bridges
#define PION_FFMPEG_INPUT_DECODE   1 // bits for each joined input: the caller decodes its video,
#define PION_FFMPEG_INPUT_SOUND    2 // and its sound is taken
#define PION_FFMPEG_INPUT_CUT_SHORT 4 // it lacks its end: a part that goes on where it stops is PION_FFMPEG_E_CUT_SHORT

#define PION_FFMPEG_E_CUT_SHORT (-10061)

#define PION_FFMPEG_JOB_DONE   0 // the input is used up; pull what is left, then finish
#define PION_FFMPEG_JOB_MORE   1
#define PION_FFMPEG_JOB_PACKET 2 // a video packet for the caller's decoder
#define PION_FFMPEG_JOB_PART   3 // a part of the input ended: before the next step the caller's decoder
                                 // has to give all its pictures, and starts anew with a key picture
#define PION_FFMPEG_JOB_PATCH  4 // a smart-video copy window ended before a dirty span in the same run;
                                 // info[0] is the next window index (1..count-1), or -1 for a trailing dirty span
#define PION_FFMPEG_JOB_PAUSED 5 // smart-video patch audio pacing reached audio limit or next clean copy window

#define PION_FFMPEG_JOB_MAX_PARTS 10000
#define PION_FFMPEG_JOB_MOST_BEFORE_US 60000000 // so far ahead of its input may a part begin: its first picture stands in
#define PION_FFMPEG_PART_CELLS 11
#define PION_FFMPEG_JOB_MIN_SPEED 62500    // 1/16, in millionths
#define PION_FFMPEG_JOB_MAX_SPEED 16000000
#define PION_FFMPEG_JOB_SOUND_RATE 48000 // of what the caller pulls and pushes

// `texts` holds NUL-terminated strings one after another: input path, output path (MP4), video filters,
// sound filters, and then those that parts name. `parts` holds `n_parts` times PION_FFMPEG_PART_CELLS numbers: start and end
// (us, from the start of the input), speed (millionths) and whether the sound keeps its pitch (0 / 1) of the
// pieces to take, in the order to put them together; and which strings, counted from the fifth, have the
// filters that only the pictures and only the sound of this part go through (they may be empty). Those of the
// pictures must give each picture at once, at its time in the output; those of the sound see the part start
// at 0 with its speed. The filters for all parts come after them and see one input without gaps that starts
// at 0. After those of the picture comes a conversion to yuv420p.
// The seventh number says from which input the part is, 0 but for joined ones: `cfg` then goes on with
// PION_FFMPEG_INPUT_* bits for each input, and `texts` has the paths of the second and all others between the sound
// filters and what parts name. Whatever the inputs are, the output is BT.709 in studio range (where FFmpeg encodes, as it is by
// its height) with 48 kHz stereo sound, of which PION_FFMPEG_JCFG_AUDIO says whether there is any; parts without are silent.
// The eighth number is a string like the fifth: what the pictures of the part go through after those filters. Those of joined
// files are BT.709 from there on, so what changes colours belongs there.
// The ninth and tenth say which pictures the part has, by when they begin in the input: the first is the last one that has begun by
// the ninth, which is no less than the start, and none begins at the tenth or later.
// The eleventh number is one more like the fifth, for the frames of which only a piece is seen, see pion_ffmpeg_web_job_views.
// An empty output path makes a preview: the caller pulls the pictures and the sound, and there is
// nothing to finish. It needs PION_FFMPEG_JCFG_ENCODE.
int64_t pion_ffmpeg_web_job_open(const char *texts, int64_t texts_len, const int64_t *parts, int32_t n_parts,
                                 const int64_t *cfg);
// Starts a preview without sound over with other parts. `texts` are the video filters and then those that
// parts name.
// With `near_ok` the key picture ahead of the first part stands in for its first one, which is quicker.
int32_t pion_ffmpeg_web_job_restart(int64_t h, const char *texts, int64_t texts_len, const int64_t *parts,
                                    int32_t n_parts, int32_t near_ok);

// Only a piece is seen of some frames, as large as all of a frame. `views` holds `n` times PION_FFMPEG_VIEW_CELLS numbers, in the
// order of the frames: from which one on and up to which one, and of the piece the left and the top side and the width, in shares
// of the frame; the others are 0. These frames are made with the filters that the eleventh number of their part names, of which
// `view` and `behind` are told the piece, and so one by one: a picture waits until the next one comes, which says in how many it is
// shown. For that they are counted as the `fps` filter does, with which the filters for all parts have to begin, for pictures that
// begin `later_us` later.
// Or the frames are those of a picture in the picture that is on its way: then the third to the sixth number say which piece of its
// picture all of the frame shows, left, top, width and height in shares of that, also beyond it, and the last four which pixels of
// the frame are needed, alike. `view` has to be there without `behind`, and opened with such numbers.
// To be called before the first step.
#define PION_FFMPEG_VIEW_CELLS 10
int32_t pion_ffmpeg_web_job_views(int64_t h, const double *views, int32_t n, int64_t later_us);
// How many pictures wait for that, or for `pull`, which makes their frames. They are as large as the file has them.
int32_t pion_ffmpeg_web_job_waiting(int64_t h);

// Has the pictures covered as soon as they come out of their files, each that is on screen there for any part of the time of a cover.
// To be called before the first step; it replaces all that were given before. `covers` holds `n` numbers, for each cover
// of these in turn, the last one on top: which input it is of; from when until when, in microseconds of that; PION_FFMPEG_HIDE_*;
// 1 for an ellipse; the width and the height of the pictures for which all the rest is; red, green and blue, 0..1, as sRGB has them;
// into how many columns and rows the whole picture is made small for PION_FFMPEG_HIDE_BLUR; the middle and the radii of the ellipse;
// how many edges the blocks have along the width, and along the height; and all of those, of which the outermost ones are its own.
#define PION_FFMPEG_HIDE_BLOCKS 0
#define PION_FFMPEG_HIDE_BLUR   1
#define PION_FFMPEG_HIDE_PLAIN  2
int32_t pion_ffmpeg_web_job_hide(int64_t h, const double *covers, int32_t n);
// For whoever decodes: the picture after the last one that was pushed begins at `next_us`, and is not pushed itself.
int32_t pion_ffmpeg_web_job_pass(int64_t h, int64_t next_us);
// When the picture begins that the file has after the one of `us`, the last of the current part, once all of that is read; INT64_MAX:
// there is none.
int64_t pion_ffmpeg_web_job_after(int64_t h, int64_t us);

// Reads one packet and does everything FFmpeg can do with it. The caller pulls (when it encodes)
// before each step, so that no more than a few pictures wait. For PION_FFMPEG_JOB_PACKET, info[9]:
// data pointer (until the next step), length, pts (us, as the frame has to be pushed), duration (us),
// key (0 / 1), whether a decoder can start over with it (0 / 1; key pictures of an open GOP refer back).
// info[7] says the decoder needs this packet but the edit list hides its picture (0 / 1), and info[8] that the edit list
// goes on elsewhere with this key picture, so that no picture behind it may refer to one before it (0 / 1).
// For PION_FFMPEG_JOB_MORE outside of copying, info[0] says whether this step sent a picture to FFmpeg's decoder (0 / 1).
// info[6], whatever it answers: up to when the current part was read, from the start of its input (us; PION_FFMPEG_UNKNOWN: nothing yet).
// `for_sound`, of what plays: the caller lacks sound and has enough pictures to go on with. Those that lie before the next sound in the file are
// kept, as packets, and come with the steps that are not.
int32_t pion_ffmpeg_web_job_step(int64_t h, int32_t for_sound, int64_t *info);
// Tighten the bounds of the pictures shown in the next part of a playback, without moving its sound.
int32_t pion_ffmpeg_web_job_cut(int64_t h, int32_t index, int64_t from_us, int64_t until_us);
// During playback, omit pictures before filtering when the next is due by late_us (INT64_MIN disables this). If decoding
// at cost_us per picture would miss lost_us, look for a keyframe by near_us. Allow time for the next part at a cut and
// stop decoding overdue pictures at the end. With skip, give up pictures up to the next keyframe once the sound is ready.
// An outside decoder can ask for a clean key picture already waiting by near_us (INT64_MIN disables this).
// Returns its time, or for FFmpeg the end of the interval skipped since the last call, in the output, or 0.
int64_t pion_ffmpeg_web_job_hurry(int64_t h, int64_t late_us, int64_t lost_us, int64_t near_us, int64_t cost_us, int32_t skip);

// A picture of the caller's decoder: `frame` makes room and gives info[8]: pointer and stride of up
// to four planes; `push` sends it to the filters. `format` is FFmpeg's name (`yuv420p`, `nv12`).
// `matrix` is an AVColorSpace, `primaries` and `transfer` are as reader_config gives them (2 = not known),
// `full` the range. RGB without it was made of studio range as if that were full: black is 16 in there, white 235.
// `short_of_blue`: RGB with it has too little blue, as libyuv makes it of BT.709 (at most 243 of 255).
int32_t pion_ffmpeg_web_job_frame(int64_t h, const char *format, int64_t format_len, int32_t width, int32_t height,
                                  int64_t *info);
int32_t pion_ffmpeg_web_job_push(int64_t h, int64_t pts_us, int64_t dur_us, int32_t matrix, int32_t full,
                                 int32_t primaries, int32_t transfer, int32_t short_of_blue);
int32_t pion_ffmpeg_web_job_push_end(int64_t h);

// The next filtered picture for the caller's encoder, yuv420p: 1 with info[9]: planes and strides as
// above in 0..5, frame number in 6, matrix in 7, and 1 in 8 for a frame that was left out; 0 when more input is needed;
// AVERROR_EOF at the end. It stays valid until the next pull. `due`: a preview that has no time for every frame needs none before
// that one, counted from its first. So those are left out for which a picture that waits (see pion_ffmpeg_web_job_views) would
// have to be made, but of each picture one is made all the same; and in their place comes the one before, with the piece it had.
int32_t pion_ffmpeg_web_job_pull(int64_t h, int64_t due, int64_t *info);
// The next filtered sound of a preview or with PION_FFMPEG_JCFG_MIX, as `pull`: 1 with info[4]: the 32-bit float samples of the first
// and of the second channel, how many each has, and the number of channels (as in an export: one stays
// one, more than two become two), at PION_FFMPEG_JOB_SOUND_RATE. No gap comes between two calls. It stays valid until the next one.
int32_t pion_ffmpeg_web_job_pull_sound(int64_t h, int64_t *info);
// With PION_FFMPEG_JCFG_MIX, the next sound for the file, which has two channels: `n` 32-bit float samples of the first and
// behind them those of the second, at PION_FFMPEG_JOB_SOUND_RATE, at most a second of each.
int32_t pion_ffmpeg_web_job_push_sound(int64_t h, const float *samples, int32_t n);
// Lays an image on what the filters give, from `from_us` up to `until_us` in the output, on top of those that were given
// before. `rgba`: 4 * width * height bytes in sRGB, the alpha not multiplied in, of which a copy is kept. Where it lies and how
// much of it is seen say `n` times 6 numbers of `poses`: from which frame on, by the number that `pull` gives, up to that of the
// next six; how much, 0..1; and x, y, width and height of the box it fills, in pixels of the output, which may reach beyond it.
// Where that begins at a whole pixel and is as large as the image, this is laid on as it is; else it is taken from between its
// pixels. To be called before the first step; for a preview only of joined files, which can then not be started over.
int32_t pion_ffmpeg_web_job_overlay(int64_t h, const uint8_t *rgba, int32_t width, int32_t height, const double *poses, int32_t n,
                                    int64_t from_us, int64_t until_us);
// Where frames of the output are made of two pictures. What the filters give waits from the frame on that was named last, and
// `pull` answers 0 then, or FFmpeg's encoder gets nothing more. cells[PION_FFMPEG_JOIN_CELLS] say what is to be done with
// the one that waits, and name the next: PION_FFMPEG_JOIN_*. `side` is another job, whose last pulled picture is the other one,
// or 0: once more the one before. NULL cells only ask. 1: a picture waits now, 0: none does. Not for a job that copies.
#define PION_FFMPEG_JOIN_NEXT   0 // the frame from which on pictures wait next; none waits yet when a job is opened
#define PION_FFMPEG_JOIN_KIND   1
#define PION_FFMPEG_JOIN_LATER  2 // 1: the one that waits is of the part that comes, 0: of the one that goes
#define PION_FFMPEG_JOIN_SHARE  3 // 0..256, of the one that comes in a dissolve, or of the colour
#define PION_FFMPEG_JOIN_EDGE   4 // the columns or rows that the one that comes has by now, even
#define PION_FFMPEG_JOIN_FROM   5 // from which side: 0 right, 1 left, 2 top, 3 bottom
#define PION_FFMPEG_JOIN_LIGHT  6 // of the colour, 16..235
#define PION_FFMPEG_JOIN_CELLS  7
#define PION_FFMPEG_JOIN_NONE     0 // it goes on as it is
#define PION_FFMPEG_JOIN_DISSOLVE 1
#define PION_FFMPEG_JOIN_COLOUR   2
#define PION_FFMPEG_JOIN_PUSH     3
#define PION_FFMPEG_JOIN_WIPE     4
int32_t pion_ffmpeg_web_job_join(int64_t h, int64_t side, const int64_t *cells);
// Has the next `join` lay one more picture on what it makes, under all images: that which `side`, another job, pulled last,
// or 0: once more the one before. cells[PION_FFMPEG_COVER_CELLS] say where and how, PION_FFMPEG_COVER_*; the picture has to be
// as large as it says. NULL cells: only keeps the picture, for a later call with 0. A `join` without this lets go of it.
#define PION_FFMPEG_COVER_X       0 // all four even, and within the picture of the output
#define PION_FFMPEG_COVER_Y       1
#define PION_FFMPEG_COVER_WIDTH   2
#define PION_FFMPEG_COVER_HEIGHT  3
#define PION_FFMPEG_COVER_RADIUS  4 // of its corners, in 256ths of a pixel, at most half of the shorter side
#define PION_FFMPEG_COVER_OPACITY 5 // 0..255
#define PION_FFMPEG_COVER_LIGHT   6 // 0..65536, how much of it a fade leaves
// The part of the picture that is laid on, in 65536ths of a pixel from its left and its top on: it may begin and end between two, and
// beyond the picture. The corners are those of that part then. All four 0: the whole picture.
#define PION_FFMPEG_COVER_PLACE_X      7
#define PION_FFMPEG_COVER_PLACE_Y      8
#define PION_FFMPEG_COVER_PLACE_WIDTH  9
#define PION_FFMPEG_COVER_PLACE_HEIGHT 10
#define PION_FFMPEG_COVER_CELLS        11
int32_t pion_ffmpeg_web_job_cover(int64_t h, int64_t side, const int64_t *cells);
// One encoded picture, in decoding order; `number` is the frame number `pull` gave.
int32_t pion_ffmpeg_web_job_packet(int64_t h, const uint8_t *data, int64_t len, int64_t number, int32_t key);
// One raw AAC-LC audio packet encoded outside FFmpeg (when PION_FFMPEG_JCFG_ENCODE_AUDIO is 1),
// stamped in 48 kHz samples (`pts_samples` may be negative for priming frames; `dur_samples` in 1..4096).
int32_t pion_ffmpeg_web_job_audio_packet(int64_t h, const uint8_t *data, int64_t len, int64_t pts_samples,
                                         int32_t dur_samples);

// For a PION_FFMPEG_JOB_COPY_SMART_VIDEO job: restricts verbatim video packet copying of the current (or upcoming,
// when paused at PION_FFMPEG_JOB_PART) run to `[copy_start_us, copy_end_us)` in input microseconds.
// Setting `copy_start_us >= copy_end_us` skips verbatim video copying for that run (bridge-only run).
int32_t pion_ffmpeg_web_job_copy_window(int64_t h, int64_t copy_start_us, int64_t copy_end_us);
// Configures `count` sorted, disjoint verbatim copy windows `[pairs[2*k], pairs[2*k+1])` (input us)
// within the current (or pending) smart-video copy run. When a window ends before another window or before
// `run_end_us`, `job_step` returns `PION_FFMPEG_JOB_PATCH` with `info[0]` = next window index (1..count-1)
// or -1 for a trailing dirty span so the caller can stream patch packets while pacing audio.
int32_t pion_ffmpeg_web_job_copy_windows(int64_t h, const int64_t *pairs, int32_t count);
// In a smart-video patch job: bounds audio advancement during a dirty span to `limit_us` (output us) while
// preventing any clean copy window's video packets from emitting until cleared (`limit_us < 0`).
int32_t pion_ffmpeg_web_job_patch_audio_limit(int64_t h, int64_t limit_us);
// Writes one H.264 or HEVC Annex B bridge packet (key packets must contain inline parameter sets + IRAP/IDR) into a
// smart-video copy job at `pts_us` with `dur_us` in output microseconds; converts to 4-byte AVCC/HVCC automatically
// when the source stream uses length-prefixed framing.
int32_t pion_ffmpeg_web_job_bridge_packet(int64_t h, const uint8_t *data, int64_t len, int64_t pts_us,
                                          int64_t dur_us, int32_t key);
// Video packet accounting for a finished job: info[3] = { bridge_written, copied_written, muxed_nb_frames } for copy jobs,
// or { 0, video_frames_in, muxed_nb_frames } for transcode jobs.
int32_t pion_ffmpeg_web_job_video_frames(int64_t h, int64_t *info);
// Whether a copy job kept the input's sound without re-encoding it (1 = copied, 0 = re-encoded or none).
int32_t pion_ffmpeg_web_job_sound_copied(int64_t h);

// How much of the output (us) is made.
int64_t pion_ffmpeg_web_job_position(int64_t h);
int32_t pion_ffmpeg_web_job_finish(int64_t h);
int32_t pion_ffmpeg_web_job_close(int64_t h);

// A GIF of `width` x `height` at `path`, which shows for ever. It takes the pictures that a preview gives, each of them
// twice, from the first to the last: `push` hands on the one that `job` gave last (`job_pull`). After the first round
// `colours` works out the 256 that all of them share, and creates the file; the second round is written. Pictures must
// come in the order of their times, at most 50 a second. `finish` completes the file, of which the last picture stays until
// `length_us`; without it the file is not whole.
int64_t pion_ffmpeg_web_gif_open(const char *path, int64_t path_len, int32_t width, int32_t height);
int32_t pion_ffmpeg_web_gif_push(int64_t h, int64_t job);
int32_t pion_ffmpeg_web_gif_colours(int64_t h);
int32_t pion_ffmpeg_web_gif_finish(int64_t h, int64_t length_us);
int32_t pion_ffmpeg_web_gif_close(int64_t h);

#endif
