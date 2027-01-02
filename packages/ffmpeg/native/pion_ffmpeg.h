#ifndef PION_NATIVE_FFMPEG_H
#define PION_NATIVE_FFMPEG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over the system FFmpeg libraries (libavformat, libavcodec, libavutil,
// libswscale, libswresample, libavfilter), FFmpeg 5.1 or later.
//
// Concurrency & lifetime safety:
// - Readers, writers and filters live in one table of 16-bit slot + 47-bit generation handles (never raw
//   pointers). Each slot packs `generation << 17 | closing << 16 | inflight` into one atomic word,
//   so an operation validates and pins its handle with a single compare-and-swap, then serializes
//   on the slot's own `conn_lock` (FFmpeg contexts are not thread-safe). `conn_lock` is never held
//   while taking `g_table_lock`.
// - `*_close` sets `closing` under `g_table_lock`, waits on the condition variable until `inflight`
//   drains, and only then frees the FFmpeg contexts, outside every lock.
// - Every length, size and rate is checked before FFmpeg sees it. Pixels are RGBA, 4 bytes each,
//   rows top-down without padding; samples are interleaved little-endian `int16_t`.
//
// Failures are negative: FFmpeg's own AVERROR codes unchanged, or one of the bridge codes below.

#define PION_FFMPEG_E_BAD_HANDLE  (-10001)
#define PION_FFMPEG_E_TABLE_FULL  (-10002)
#define PION_FFMPEG_E_BAD_ARG     (-10003)
#define PION_FFMPEG_E_NO_STREAM   (-10004) // the input has none of the requested streams
#define PION_FFMPEG_E_NO_CODEC    (-10005) // this FFmpeg build has no such decoder / encoder
#define PION_FFMPEG_E_LIMIT       (-10006) // a picture or buffer past the limits below
#define PION_FFMPEG_E_STATE       (-10007) // a writer that is finished or that failed before
#define PION_FFMPEG_E_BAD_OPTION  (-10008) // an encoder option the encoder does not have, or a value it cannot have
#define PION_FFMPEG_E_NOMEM       (-10009)
#define PION_FFMPEG_E_NO_DEPTH    (-10013) // HDR, and the encoder or the pixel format named has less than 10 bits a colour
#define PION_FFMPEG_E_NO_PASSES   (-10014) // two passes, and the encoder cannot, or not with statistics in a file of the caller's
#define PION_FFMPEG_E_NO_TEXT     (-10012) // subtitles that are pictures, or that nothing here can read as text
#define PION_FFMPEG_E_NO_BITMAPS  (-10015) // subtitles that are text where pictures were asked for
#define PION_FFMPEG_E_NO_CANVAS   (-10016) // subtitles in a file that says no size, neither theirs nor that of a picture
#define PION_FFMPEG_E_NO_CAPTIONS (-10017) // no closed captions, or none in that channel
#define PION_FFMPEG_E_CAPTIONS_708 (-10018) // none of CEA-608, but some of CEA-708
#define PION_FFMPEG_E_BAD_COVER   (-10011) // the cover is no JPEG or PNG picture
#define PION_FFMPEG_E_VERSION     (-10010) // a library has another major version than the headers; strerror names it

// A reader's feed. Once its reader got one of these, every later call on the reader answers it too.
#define PION_FFMPEG_E_FEED_TIMEOUT (-10051) // nobody gave a byte for the feed's timeout while the reader waited
#define PION_FFMPEG_E_FEED_FAILED  (-10052) // `feed_fail` was called
#define PION_FFMPEG_E_FEED_CLOSED  (-10053) // the feed was closed, or had been over before, while something was needed

// A reader's too: an MP4 or MOV whose index lies at its end, from an input that cannot go back (a server without ranges, a
// pipe, parts). It opens, but what the index speaks of has gone by.
#define PION_FFMPEG_E_INDEX_LAST (-10070)

// Files that no reader opens.
#define PION_FFMPEG_E_DASH   (-10067) // a DASH manifest, with an FFmpeg before 8.0
#define PION_FFMPEG_E_SCRIPT (-10068) // an AviSynth script

// Connections (`reader_open_url`, `writer_open_url`). NET_TIMEOUT and what broke the connection stay a reader's answer.
#define PION_FFMPEG_E_NET_NO_PROTOCOL (-10061) // this FFmpeg build lacks a protocol of the list; strerror names it
#define PION_FFMPEG_E_NET_NOT_ALLOWED (-10062) // the address, or one it leads to, needs a protocol that is not on the list
#define PION_FFMPEG_E_NET_TIMEOUT     (-10063)
#define PION_FFMPEG_E_NET_CANCELLED   (-10064)
#define PION_FFMPEG_E_NET_UNVERIFIED  (-10065) // this FFmpeg cannot check a server's certificate; strerror says why
#define PION_FFMPEG_E_NET_UNGUARDED   (-10066) // this FFmpeg would open what such a playlist names without asking the list

// An output of the format `tee` that may not fail did, when it was opened or later; strerror says which and why.
#define PION_FFMPEG_E_OUTPUT (-10069)

// An outlet (`writer_open_outlet`).
#define PION_FFMPEG_E_OUTLET_FULL   (-10091) // as much waits as may, and nobody took any for the outlet's timeout
#define PION_FFMPEG_E_OUTLET_CLOSED (-10092) // `outlet_close` was called while the writer went on
#define PION_FFMPEG_E_OUTLET_BROKEN (-10093) // to the one who takes: the writer failed, or was closed before `finish`
#define PION_FFMPEG_E_OUTLET_EMPTY  (-10094) // `outlet_next`: nothing came in that time; ask again

// Cameras, microphones and screens.
#define PION_FFMPEG_E_NO_DEVICES    (-10121) // no such kind of device: nobody registered those of libavdevice, or this FFmpeg lacks it
#define PION_FFMPEG_E_DEVICE_MODE   (-10122) // the device does not give that size, rate or number of channels
#define PION_FFMPEG_E_DEVICE_SILENT (-10123) // it gave nothing for as long as the caller allows
#define PION_FFMPEG_E_DEVICE_GONE   (-10124) // it was unplugged, or ended by itself
#define PION_FFMPEG_E_NO_ACCESS     (-10125) // the system does not let this program at it
#define PION_FFMPEG_E_NO_CAPTURE    (-10126) // nothing here can: another system, or a screen of Wayland
#define PION_FFMPEG_E_NO_PURPOSE    (-10127) // macOS: the app does not say what it wants the camera or the microphone for

// `reader_next_decoded`: as many pictures are held as RCFG_SURFACES allows. The one that is due waits: close another, call again.
#define PION_FFMPEG_E_SURFACES_HELD (-10131)

// Filter graphs.
#define PION_FFMPEG_E_FILTER_REFUSED (-10020) // a filter or an option that reaches outside the graph
#define PION_FFMPEG_E_NO_FILTER      (-10021) // this FFmpeg build has no such filter
#define PION_FFMPEG_E_FILTER_OPTION  (-10022) // the filter has no such option
#define PION_FFMPEG_E_BAD_GRAPH      (-10023) // malformed, or its open ends are not the inputs and one output, or those named
#define PION_FFMPEG_E_OUTPUT_FULL    (-10024) // take from the other outputs first, or close them
#define PION_FFMPEG_E_COMMAND_TARGET (-10025) // no filter of the graph has that name, or several have
#define PION_FFMPEG_E_COMMAND_VALUE  (-10026) // the option cannot have that value, or not while the filter runs
#define PION_FFMPEG_E_NO_FONT        (-10027) // `subtitles` or `ass` has text to draw, and there is no font at all, or `transcode_want_letters`

// How streams are marked, and files inside a file. Right after one of these, `strerror` on the same thread says which.
#define PION_FFMPEG_E_MARK           (-10085) // no disposition, or one that nobody can give
#define PION_FFMPEG_E_MARK_STREAM    (-10086) // the new file has no such stream
#define PION_FFMPEG_E_MARK_FORMAT    (-10087) // the output container does not keep it
#define PION_FFMPEG_E_ATTACHED       (-10088) // no name, no data, no MIME type, or a container that holds none
#define PION_FFMPEG_E_ATTACHED_LIMIT (-10089)

#define PION_FFMPEG_MAX_SIDE      65535
#define PION_FFMPEG_MAX_PIXELS    ((int64_t)1 << 28) // 1 GiB of RGBA
#define PION_FFMPEG_MAX_RATE      768000
#define PION_FFMPEG_MAX_CHANNELS  64
#define PION_FFMPEG_NAME_CAP      64
#define PION_FFMPEG_MAX_TRACKS    32   // of sound, read or written at once
#define PION_FFMPEG_MAX_SURFACES  64   // of one reader, held at once
#define PION_FFMPEG_MAX_TAGS      1024 // of one stream, or of the file
#define PION_FFMPEG_MAX_CHAPTERS  10000
#define PION_FFMPEG_MAX_CUES      1000000 // of one file
#define PION_FFMPEG_MAX_CUE_TEXT  ((int64_t)1 << 28) // bytes of all of them
#define PION_FFMPEG_MAX_COVER     ((int64_t)1 << 26) // bytes
#define PION_FFMPEG_MAX_ATTACHED  ((int64_t)1 << 28) // bytes of all attachments that go into a file
#define PION_FFMPEG_MAX_ATTACHMENTS 1000

#define PION_FFMPEG_KIND_OTHER    0
#define PION_FFMPEG_KIND_VIDEO    1
#define PION_FFMPEG_KIND_AUDIO    2
#define PION_FFMPEG_KIND_SUBTITLE 3
#define PION_FFMPEG_KIND_PASSED   4 // `reader_next_step` alone

// Pictures are RGBA: 4 bytes a pixel, or where a configuration says DEEP or WIDE 8, as 16-bit numbers in the order of
// the machine (little-endian on every one that this runs on). How their colours are to be read:
#define PION_FFMPEG_TRANSFER_SDR  0
#define PION_FFMPEG_TRANSFER_PQ   1 // HDR10: SMPTE ST 2084, BT.2020
#define PION_FFMPEG_TRANSFER_HLG  2 // ARIB STD-B67, BT.2020

// How bright an HDR film gets, and the display it was made on (SMPTE ST 2086).
#define PION_FFMPEG_LIGHT_MOST     0 // the brightest pixel, cd/m2 (MaxCLL)
#define PION_FFMPEG_LIGHT_AVERAGE  1 // the brightest picture on average, cd/m2 (MaxFALL)
#define PION_FFMPEG_LIGHT_COLORS   2 // x and y of red, green, blue and white, in steps of 1/50000
#define PION_FFMPEG_LIGHT_MAX      10 // the display's own, in steps of 1/10000 cd/m2
#define PION_FFMPEG_LIGHT_MIN      11
#define PION_FFMPEG_LIGHT_CELLS    12

// What is not known in an int64 cell.
#define PION_FFMPEG_UNKNOWN INT64_MIN

const char *pion_ffmpeg_version(void);
const char *pion_ffmpeg_license(void);
void pion_ffmpeg_set_log_level(int32_t level);
// Describes `code` in at most `cap` bytes with the NUL.
void pion_ffmpeg_strerror(int32_t code, char *buf, int64_t cap);
// 1 when this FFmpeg build has the encoder / decoder of that name (NUL-terminated at `len`).
int32_t pion_ffmpeg_has_codec(const char *name, int64_t len, int32_t encoder);

// Capability lists: each writes sorted, deduplicated NUL-terminated UTF-8 names into `*out`
// (free it with pion_ffmpeg_free) and returns the length in bytes (0 with NULL when empty, < 0 on error).
#define PION_FFMPEG_LIST_DEMUXERS        1
#define PION_FFMPEG_LIST_MUXERS          2
#define PION_FFMPEG_LIST_FILTERS         3
#define PION_FFMPEG_LIST_PIXEL_FORMATS   4
#define PION_FFMPEG_LIST_SAMPLE_FORMATS  5
#define PION_FFMPEG_LIST_CHANNEL_LAYOUTS 6
#define PION_FFMPEG_LIST_HWACCELS        7
#define PION_FFMPEG_LIST_DISPOSITIONS    8
#define PION_FFMPEG_LIST_COLORS          9

int64_t pion_ffmpeg_list(int32_t kind, uint8_t **out);

// Loads OpenH264 from an absolute path, for an FFmpeg whose `libopenh264` encoder looks for it among the
// loaded libraries (bundled/), and proves that the encoder opens. It stays loaded. AVERROR_INVALIDDATA: the file
// itself is no OpenH264 2.7. EEXIST: the process already has another OpenH264, which the encoder would go on using.
// Linux only (ENOSYS).
int32_t pion_ffmpeg_load_openh264(const char *path, int64_t len);
void pion_ffmpeg_free(void *p);

// Reader configuration cells.
#define PION_FFMPEG_RCFG_VIDEO    0 // 0 = no video, 1 = the best stream of it, n = stream n - 2
#define PION_FFMPEG_RCFG_AUDIO    1 // decode sound: the streams listed, or the best one
#define PION_FFMPEG_RCFG_WIDTH    2 // output size; 0 = the source's (one 0: keep the aspect ratio)
#define PION_FFMPEG_RCFG_HEIGHT   3
#define PION_FFMPEG_RCFG_RATE     4 // output sample rate; 0 = the source's
#define PION_FFMPEG_RCFG_CHANNELS 5 // output channels; 0 = the source's
#define PION_FFMPEG_RCFG_THREADS  6 // decoder threads; 0 = automatic
#define PION_FFMPEG_RCFG_UPRIGHT  7 // pictures as they are shown: turned, mirrored, with square pixels
#define PION_FFMPEG_RCFG_TRACKS   8 // how many audio streams are listed: their indexes follow the cells
#define PION_FFMPEG_RCFG_TO_SDR   9 // pictures of HDR (PQ, HLG) as those of SDR
#define PION_FFMPEG_RCFG_HARDWARE 10 // decode pictures with the system's video hardware where it can
#define PION_FFMPEG_RCFG_FLOAT    11 // samples as 32-bit floats instead of 16-bit integers
#define PION_FFMPEG_RCFG_DEEP     12 // pictures with 16 bits a colour
#define PION_FFMPEG_RCFG_INPUT    13 // bytes of what the caller says of the input (see remux_input), behind the listed streams
// How many pictures the caller may hold where the video hardware put them (`reader_next_decoded`); 0 = none. Needs HARDWARE,
// and E_BAD_ARG with what only RGBA can have: WIDTH, HEIGHT, DEEP.
#define PION_FFMPEG_RCFG_SURFACES 14
// 1 = leave codec conformance cropping unapplied (`-apply_cropping 0`); 0 = apply cropping (default).
#define PION_FFMPEG_RCFG_UNCUT    15
#define PION_FFMPEG_RCFG_CELLS    16

// What the caller says of an input. Right after one of these, `strerror` on the same thread names the option or format,
// and for a refused one what to do instead.
#define PION_FFMPEG_E_INPUT_REFUSED (-10081) // an option or format that opens other files, connects, or was not looked at
#define PION_FFMPEG_E_INPUT_OPTION  (-10082) // no such option of that format, not that value, or a missing one
#define PION_FFMPEG_E_INPUT_FORMAT  (-10083) // this FFmpeg build has no such format, or it is none for this source
#define PION_FFMPEG_E_INPUT_CUT     (-10084) // the input breaks off before its end, or is empty

// Opens a file (only FFmpeg's `file` protocol, also for whatever the file refers to), or a copy of
// `data` (no protocol at all). Returns a handle or a negative status.
int64_t pion_ffmpeg_reader_open(const char *path, int64_t path_len, const int64_t *cfg);
int64_t pion_ffmpeg_reader_open_bytes(const uint8_t *data, int64_t len, const int64_t *cfg);

// `open_bytes` without the copy: `data` has to stay as it is until `let_go(keeper)`. That comes once, whatever this answers:
// here if nothing was opened, else when the reader is closed, on the thread that closes it. NULL: nobody has to be told, since
// `data` outlives the reader.
int64_t pion_ffmpeg_reader_open_kept(const uint8_t *data, int64_t len, const int64_t *cfg, void (*let_go)(void *), void *keeper);

// A feed: an input of `size` bytes that the caller fetches from wherever it is, in the ranges its one reader asks
// for. FFmpeg connects to nobody. The reader's calls (`open_feed`, `next`, `seek`) wait for what
// they need, so another thread has to serve the feed, from before `open_feed` until `feed_next` answers 0. No wait
// goes on for more than `timeout_ms` (1 or more) without a byte that was wanted: then the feed is over, whatever
// became of the serving thread. Not in the browser build, where nothing can wait.
int64_t pion_ffmpeg_feed_new(int64_t size, int32_t timeout_ms);
// Waits until something is wanted: 1 with range[0] = the offset and range[1] = the length (> 0) of what is
// missing now, 0 once the feed is over (its reader or itself closed, failed or timed out). What was not given
// is answered again.
int32_t pion_ffmpeg_feed_next(int64_t h, int64_t *range);
// Bytes of the input from `offset` on, any number at a time. 1 when some of them were wanted, 0 when they were
// not (the reader went elsewhere, has enough for now, or the feed is over): stop there and ask `feed_next`.
int32_t pion_ffmpeg_feed_give(int64_t h, int64_t offset, const uint8_t *data, int64_t len);
// The rest cannot be had: the reader gets PION_FFMPEG_E_FEED_FAILED at once. Idempotent; the first reason stays.
int32_t pion_ffmpeg_feed_fail(int64_t h);
// Ends every wait on it, here and in its reader.
int32_t pion_ffmpeg_feed_close(int64_t h);
// As `reader_open`. A feed takes one reader ever (PION_FFMPEG_E_BAD_ARG for a second one); closing that ends it.
int64_t pion_ffmpeg_reader_open_feed(int64_t feed, const int64_t *cfg);

// A bell: `bell_wait` answers how often it rang, once that is no longer `heard` or after `timeout_ms` (negative = no
// limit); PION_FFMPEG_E_BAD_HANDLE once it is closed, which wakes everyone.
int64_t pion_ffmpeg_bell_new(void);
// A clock that is never set back, to say when to wake up. Its 0 means nothing.
int64_t pion_ffmpeg_now_ms(void);
int32_t pion_ffmpeg_bell_ring(int64_t h);
int64_t pion_ffmpeg_bell_wait(int64_t h, int64_t heard, int64_t timeout_ms);
int32_t pion_ffmpeg_bell_close(int64_t h);

// Devices as one input. `text`: for each its FFmpeg format and its id, both with their NUL. `cells`: DCFG_CELLS for each,
// at most one of pictures and one of sound. Only the formats of a short list, only fixed options. Second 0 is when all
// of them had something; it returns no sooner.
#define PION_FFMPEG_DCFG_SOUND     0
#define PION_FFMPEG_DCFG_WIDTH     1 // with HEIGHT; 0 = as the device likes
#define PION_FFMPEG_DCFG_HEIGHT    2
#define PION_FFMPEG_DCFG_FPS       3 // FPS / FPS_DEN pictures a second; 0 = as the device likes
#define PION_FFMPEG_DCFG_FPS_DEN   4
#define PION_FFMPEG_DCFG_CURSOR    5 // of screens: draw it
#define PION_FFMPEG_DCFG_X         6 // of screens: the corner of the part wanted
#define PION_FFMPEG_DCFG_Y         7
#define PION_FFMPEG_DCFG_RATE      8 // 0 = as the device likes
#define PION_FFMPEG_DCFG_CHANNELS  9
#define PION_FFMPEG_DCFG_DELAY_US  10 // sound comes that much later than the device says
#define PION_FFMPEG_DCFG_SILENT_US 11 // nothing for that long is E_DEVICE_SILENT
#define PION_FFMPEG_DCFG_CELLS     12
int64_t pion_ffmpeg_reader_open_devices(const char *text, int64_t text_len, const int64_t *cells, int32_t n,
                                        const int64_t *cfg);
// What a reader of devices has done so far, CAPTURE_CELLS; BAD_ARG for any other. Does not wait for a read.
#define PION_FFMPEG_CAPTURE_STARTED_US      0 // second 0 by the clock that nobody sets
#define PION_FFMPEG_CAPTURE_DROPPED_FRAMES  1 // no room: the caller read too slowly
#define PION_FFMPEG_CAPTURE_DROPPED_SAMPLES 2 // .. by the device's rate
#define PION_FFMPEG_CAPTURE_DAMAGED_FRAMES  3 // the device said so
#define PION_FFMPEG_CAPTURE_MISSING_FRAMES  4 // by the gaps in the device's times
#define PION_FFMPEG_CAPTURE_MISSING_SAMPLES 5 // .. filled with silence, by the caller's rate
#define PION_FFMPEG_CAPTURE_PICTURE_STATUS  6 // why that device gives nothing any more, 0 while nothing is wrong with it
#define PION_FFMPEG_CAPTURE_SOUND_STATUS    7
#define PION_FFMPEG_CAPTURE_SURPLUS_SAMPLES 8 // more than time went by: cut out, by the caller's rate
#define PION_FFMPEG_CAPTURE_CELLS           9
int32_t pion_ffmpeg_reader_capture(int64_t h, int64_t *cells);
// The recording ends at this moment. Returns at once; the reader still gives what the devices took until then, pictures
// and sound to the same moment, and after it its end (0). An error of a device ends the others in the same way.
int32_t pion_ffmpeg_reader_capture_end(int64_t h);

// Parts: an input whose bytes the caller brings from the first to the last, in pieces, without being asked. `format`:
// mpegts, mov, aac, mp3, or one without a header (rawvideo, s16le, ...). `bell` rings when the reader has used up a piece and when the parts are over. The reader's
// calls wait for the next piece, at most `timeout_ms` (1 or more). Not in the browser build.
int64_t pion_ffmpeg_parts_new(int64_t bell, const char *format, int64_t format_len, int32_t timeout_ms);
// 1 when it was taken (it never waits), 0 when nobody wants it: the reader is closed, or the parts failed. No bytes at
// all (`len` 0) only say that more is on its way: the reader's `timeout_ms` begins anew.
int32_t pion_ffmpeg_parts_give(int64_t h, const uint8_t *data, int64_t len);
// out[2]: how many pieces and bytes the reader has not used up.
int32_t pion_ffmpeg_parts_waiting(int64_t h, int64_t *out);
// Behind the last piece the reader finds the end, or PION_FFMPEG_E_FEED_FAILED. Idempotent; the first one stays.
int32_t pion_ffmpeg_parts_end(int64_t h);
int32_t pion_ffmpeg_parts_fail(int64_t h);
int32_t pion_ffmpeg_parts_close(int64_t h);
// As `reader_open_feed`. `reader_seek` cannot go back here: it leaves out what ends before that time.
int64_t pion_ffmpeg_reader_open_parts(int64_t parts, const int64_t *cfg);
// FFmpeg connects by itself. `text` holds two NUL-terminated strings, `text_len` bytes with both NULs: the protocols it
// may use, with commas between them (empty: those that the address needs; "file" only if `url` is one), and options of
// the protocol and the format as `key=value` lines. Whatever a playlist or a redirect leads to is held to the same
// list. Certificates are checked unless the options say `tls_verify=0`. Opening may take `timeout_ms` in all, then
// every call that reads or seeks; 0 = no limit. `cancel` is one of `cancel_new`, or 0, and ends the opening alone;
// later `reader_close` does. The list says nothing of IP addresses, and no limit ends the system's look-up of a name.
int64_t pion_ffmpeg_reader_open_url(const char *url, int64_t url_len, const char *text, int64_t text_len,
                                    int32_t timeout_ms, int64_t cancel, const int64_t *cfg);
int32_t pion_ffmpeg_has_protocol(const char *name, int64_t len);
int64_t pion_ffmpeg_cancel_new(void);
int32_t pion_ffmpeg_cancel(int64_t h); // for good: what is opened with it from now on fails too
int32_t pion_ffmpeg_cancel_close(int64_t h);
// What the input's own clock says where the reader's times are 0.
int32_t pion_ffmpeg_reader_clock(int64_t h, int64_t *start_us);
int32_t pion_ffmpeg_reader_close(int64_t h);

// info[4]: duration (us) or UNKNOWN, bit rate (0 = unknown), selected video stream or -1, selected
// (first) audio stream or -1. `format` takes NAME_CAP bytes. Returns the number of streams.
int32_t pion_ffmpeg_reader_info(int64_t h, int64_t *info, char *format);

// info[16]: kind, width, height, frame rate num / den, sample aspect ratio num / den (0 = unknown),
// clockwise rotation in degrees to show the picture upright (0..359), sample rate, channels,
// duration (us) or UNKNOWN, bit rate, attached picture (0 / 1), default (0 / 1), PION_FFMPEG_TRANSFER_*,
// mirrored (0 / 1, horizontal flip applied before rotation).
// `codec` and `pixel_format` take NAME_CAP bytes each.
int32_t pion_ffmpeg_reader_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format);

// Extra details of stream `index`: `*level` (UNKNOWN when unset, never -99), and 5 NUL-terminated
// strings of NAME_CAP bytes each in `names`: profile, color_primaries, color_transfer, color_space,
// color_range (all empty when unset or unknown).
int32_t pion_ffmpeg_reader_stream_detail(int64_t h, int32_t index, int64_t *level, char *names);

// The programs of the file (MPEG-TS): `*out` (free it with pion_ffmpeg_free) holds `n_ints` (int64),
// then `n_ints` int64 cells (for each program: id, program_num, n_streams, stream indexes..., n_tags),
// then the tag name/value pairs of each program as NUL-terminated UTF-8 strings. Returns how many programs.
int64_t pion_ffmpeg_reader_programs(int64_t h, uint8_t **out);

// light[PION_FFMPEG_LIGHT_CELLS] of video stream `index`: what the container says, or the last picture read where that
// says something itself. 0 for what nobody says. Returns 1 when anything is known, else 0.
int32_t pion_ffmpeg_reader_light(int64_t h, int32_t index, int64_t *light);

// The tags of stream `index`, or of the file itself with -1: names and values in turn, each UTF-8 with a NUL, in
// `*out` (free it with pion_ffmpeg_free). Returns the length in bytes.
int64_t pion_ffmpeg_reader_tags(int64_t h, int32_t index, uint8_t **out);

// The chapters of the file: `*out` (free it with pion_ffmpeg_free) holds start and end (int64, us) of each, then
// their titles, each UTF-8 with a NUL. Returns how many there are.
int64_t pion_ffmpeg_reader_chapters(int64_t h, uint8_t **out);

// The file's first cover, a whole picture file (JPEG or PNG as a rule), in `*out` (free it with
// pion_ffmpeg_free). Returns its length, 0 with NULL when there is none.
int64_t pion_ffmpeg_reader_cover(int64_t h, uint8_t **out);

// Makes a reader that was opened without video and audio read subtitle stream `stream` (-1: the default one, or the
// first), whose subtitles are pictures (PGS, DVD, DVB, XSUB): E_NO_BITMAPS when they are text. The colours are given as
// pictures of `transfer` have them (PION_FFMPEG_TRANSFER_*): in HDR white is 203 cd/m2. pion_ffmpeg_reader_seek then goes
// to what is on at that time; pion_ffmpeg_reader_next gives nothing.
int32_t pion_ffmpeg_reader_bitmaps(int64_t h, int32_t stream, int32_t transfer);
// Same as `pion_ffmpeg_reader_bitmaps`, with an optional explicit canvas size (`width` and `height` both 0 = infer from
// the subtitle stream or a sibling video stream, else both positive within `PION_FFMPEG_MAX_SIDE`/`PION_FFMPEG_MAX_PIXELS`).
int32_t pion_ffmpeg_reader_bitmaps_canvas(int64_t h, int32_t stream, int32_t transfer, int32_t width, int32_t height);
// The next subtitle: info[5] = start, end (us; UNKNOWN = the input ends without saying), width and height of the canvas
// that places are in, number of rectangles. `*out` (free it with pion_ffmpeg_free) holds x, y, width, height and whether
// it is forced (int64) of each, then their pictures, RGBA with 4 bytes a pixel. Returns its length, 0 at the end. It reads
// on to the subtitle after that, which may take long; a close from another thread ends it. After AVERROR_INVALIDDATA, for
// one that is damaged, the next call goes on behind it.
int64_t pion_ffmpeg_reader_bitmap(int64_t h, uint8_t **out, int64_t *info);

// The text of subtitle stream `stream` (-1: the default one, or the first) of a file, or of `data` when `path` is
// NULL, which is read to its end for that. `*out` (free it with pion_ffmpeg_free) holds start and end (int64, us) of
// each cue, then for each its plain text and the same with the codes of ASS (`{\\i1}`), empty when it has none; UTF-8
// with a NUL. Returns how many there are.
int64_t pion_ffmpeg_subtitles(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len, int32_t stream,
                              uint8_t **out);
// Same as `pion_ffmpeg_subtitles`, with `fix_duration` (0 or 1): when 1, clamps each cue's end time to the next strictly
// later cue's start time when open-ended or overlapping (`-fix_sub_duration`).
int64_t pion_ffmpeg_subtitles_ex(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len, int32_t stream,
                                 int32_t fix_duration, uint8_t **out);

// The closed captions (CEA-608) in the pictures of stream `stream`, or in a track of their own; -1: such a track, or else the
// best video. `channel`: 1 to 4 as in CC1 to CC4, 0 = the one that says something first. As pion_ffmpeg_subtitles, but never
// 0 cues: E_NO_CAPTIONS, E_CAPTIONS_708, or AVERROR_INVALIDDATA where damage was left out and nothing else is there.
// `about` gets two cells: the channel they are of, and whether damage was left out or the file breaks off.
int64_t pion_ffmpeg_captions(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len, int32_t stream,
                             int32_t channel, int64_t *about, uint8_t **out);

// Decodes the next frame of the selected streams. Returns its length in bytes with `*out` (free it
// with pion_ffmpeg_free) and info[9]: kind, pts (us), duration (us, 0 = unknown), width, height,
// sample rate, channels, samples per channel, stream; 0 at the end; or a negative status. `*out` is NULL with both of these.
int64_t pion_ffmpeg_reader_next(int64_t h, uint8_t **out, int64_t *info);

// The next sound alone, as above. Packets of pictures before it wait in the reader, still compressed. Calls that give pictures
// take those first. Reading stops when the packets reach `most` bytes, counting an extra 1024 bytes each. The last can go over.
//   Silence, with info[3] = 1, stands for sound that a film does not have, so that nobody reads through all of it for the next one:
// after 10 s of pictures without sound, or 2 s with `wait` except on a feed. There it is 10 s however fast the pieces come.
// Silence goes by the clock of the pictures. Sound that comes too late is left out.
//   Of recordings that were joined one may have no sound. Silence for all of it comes before the sound of the next. Once this was
// called reader_next gives it too, in step with the pictures. What lies behind a sound says to which of them that belongs, so up to
// 1 s of it is read ahead.
//   Without `wait` it takes what is here. When a feed or parts need more input it returns 0 with info[0] = -1. It still waits
// where only the demuxer knows what it needs, e.g. for the rest of a packet larger than those before it.
//   With `wait` it waits for the input. On reaching `most`, a reader other than a feed can give silence up to the pictures read.
//   0 with info[0] = -2 means that the packets fill the space. Take pictures first, even with `wait`.
//   0 with info[0] = 0 ends the sound. With video, reader_next reports a cut after the last picture. Without video the sound
// itself reports it. E_BAD_ARG for devices, which have no sound to look for.
int64_t pion_ffmpeg_reader_next_sound(int64_t h, int64_t most, int32_t wait, uint8_t **out, int64_t *info);

// Which of the recordings that were joined into the input the last picture, sound or silence given is of: 0 = the first, and one
// more each time the clock of the pictures goes back by more than 1 s or on by more than 10 minutes. After a seek the one in which
// the time was found is 0; parts, which only go forward, count on. Always 0 without pictures and for devices.
int64_t pion_ffmpeg_reader_recording(int64_t h);

// The same, but a picture is still on its way: `*out` goes to pion_ffmpeg_reader_picture, exactly once, also after the reader
// was closed. That spares a block of memory and a copy for each. Sound comes as ever.
int64_t pion_ffmpeg_reader_next_late(int64_t h, uint8_t **out, int64_t *info);
// Writes `picture` as RGBA to `to`, which has the `len` bytes that reader_next_late returned, and frees it, also with an
// error: with `to` NULL (E_BAD_ARG) it only does that. For what pion_ffmpeg_filter_next_late gave, `h` is 0.
int32_t pion_ffmpeg_reader_picture(int64_t h, uint8_t *picture, uint8_t *to, int64_t len);
// Where the bytes of `picture` lie until then, if they are there already, one row behind the other; else NULL, and for more
// than 16 MiB, where reader_picture asks for large pages.
const uint8_t *pion_ffmpeg_late_bytes(const uint8_t *picture);

// `reader_next_late`, but a picture may stay in the memory of the video hardware, uncopied: info[5] is 1 then, info[6] a handle
// for the functions below, `*out` NULL, and the call returns 1. The caller closes it. `info` has 11 cells here: such a picture
// is to be mirrored, left to right, if info[8] is 1, then turned clockwise by info[7] degrees (0, 90, 180, 270) and shown with
// the size info[9] x info[10]. RCFG_UPRIGHT and RCFG_TO_SDR are only about RGBA.
// So far only VideoToolbox (macOS, iOS) does that; pictures of others, those decoded in software and those of films cut off at
// the left or the top come as `reader_next_late` gives them, with 0 in info[5]. With as many held as RCFG_SURFACES says the
// call answers E_SURFACES_HELD, and what comes next, sound too, waits.
int64_t pion_ffmpeg_reader_next_decoded(int64_t h, uint8_t **out, int64_t *info);
// `reader_next_decoded`, but it comes back for each picture too that is decoded only because one behind it needs it, between the
// keyframe and the place that `reader_seek` was asked for: it returns 1 then, info[0] is KIND_PASSED, info[1] and info[2] are its
// times, and nothing was copied. So whoever wants to be somewhere else by now need not wait for the rest of the way.
int64_t pion_ffmpeg_reader_next_step(int64_t h, uint8_t **out, int64_t *info);
// The picture that `reader_next_step` passed last, given as `reader_next_decoded` gives one, as often as it is asked for. 0: there
// is none, since the next one was given or the reader went elsewhere.
int64_t pion_ffmpeg_reader_passed(int64_t h, uint8_t **out, int64_t *info);
// How many pictures of this reader are held.
int32_t pion_ffmpeg_reader_surfaces(int64_t h);

// `*picture` is the system's own object, a CVPixelBufferRef, with the colours of the film said on it. It stays readable until
// `*hold` goes to `surface_return`, exactly once, also when the surface or its reader is closed before.
int32_t pion_ffmpeg_surface_borrow(int64_t h, void **picture, void **hold);
void pion_ffmpeg_surface_return(void *hold);
// This very picture as `reader_next_late` would have given it. `*out` goes to `reader_picture`, with 0 for the reader. The
// surface stays.
int64_t pion_ffmpeg_surface_rgba(int64_t h, uint8_t **out, int64_t *info);
// From here on the hardware may write into that memory again. Waits for nobody.
int32_t pion_ffmpeg_surface_close(int64_t h);

// Whether the last picture was decoded in hardware (0 / 1), and not by software of the system either.
int32_t pion_ffmpeg_reader_hardware(int64_t h);

// Moves to `pos_us` (>= 0): the next frame of each stream is the first one that ends after it.
int32_t pion_ffmpeg_reader_seek(int64_t h, int64_t pos_us);

// Drops decoded video frames whose end (`pts_us + duration_us`) is at or before `min_pts_us`
// before GPU download, colour conversion, and RGBA allocation; `PION_FFMPEG_UNKNOWN` clears it.
// Audio is unaffected. A seek clears it, as does a picture on a feed or in joined
// recordings that starts more than one second before the previous picture ends.
int32_t pion_ffmpeg_reader_skip_video(int64_t h, int64_t min_pts_us);

// Returns and resets the number of video frames skipped by `pion_ffmpeg_reader_skip_video`
// since the last call, or a negative error code on an invalid handle.
int64_t pion_ffmpeg_reader_take_skipped_video(int64_t h);

// Video decoder frame-discard modes for `pion_ffmpeg_reader_video_discard`.
#define PION_FFMPEG_DISCARD_DEFAULT  0
#define PION_FFMPEG_DISCARD_NONREF   1
#define PION_FFMPEG_DISCARD_BIDIR    2
#define PION_FFMPEG_DISCARD_NONINTRA 3
#define PION_FFMPEG_DISCARD_NONKEY   4
#define PION_FFMPEG_DISCARD_ALL      5

// Controls which video frames the decoder itself skips (`AVCodecContext::skip_frame`).
// `pion_ffmpeg_reader_seek` resets it to `PION_FFMPEG_DISCARD_DEFAULT`.
int32_t pion_ffmpeg_reader_video_discard(int64_t h, int32_t mode);

// Seeks forward directly to the first video keyframe at or after `min_pts_us` without
// frame-accurate catch-up (`skip_us` is cleared). Returns 1 if sought, 0 if no keyframe
// exists at or after `min_pts_us` or the input is not seekable (leaving position unchanged),
// or a negative error code.
int32_t pion_ffmpeg_reader_seek_keyframe(int64_t h, int64_t min_pts_us);

// Writer configuration cells.
#define PION_FFMPEG_WCFG_VIDEO     0
#define PION_FFMPEG_WCFG_WIDTH     1
#define PION_FFMPEG_WCFG_HEIGHT    2
#define PION_FFMPEG_WCFG_FPS_NUM   3
#define PION_FFMPEG_WCFG_FPS_DEN   4
#define PION_FFMPEG_WCFG_VBITRATE  5 // 0 = the encoder's default
#define PION_FFMPEG_WCFG_THREADS   6
#define PION_FFMPEG_WCFG_INDEX_FIRST 7 // MP4 and MOV: the index goes to the beginning; `finish` writes the file twice
#define PION_FFMPEG_WCFG_VTAGS     8 // tags of the video stream
#define PION_FFMPEG_WCFG_TRACKS    9 // audio streams: ACFG_CELLS for each follow the cells
#define PION_FFMPEG_WCFG_SUBTITLES 10 // subtitle streams: SCFG_CELLS for each follow those of the audio streams
#define PION_FFMPEG_WCFG_VARIABLE  11 // pictures keep the times they are given; the rate is only what to expect
#define PION_FFMPEG_WCFG_DEEP      12 // the pictures given have 16 bits a colour
#define PION_FFMPEG_WCFG_TRANSFER  13 // what they are, for the file to say: PION_FFMPEG_TRANSFER_*
#define PION_FFMPEG_WCFG_LIGHT     14 // LIGHT_CELLS of an HDR film, for the file to say; all 0 = nothing is said
#define PION_FFMPEG_WCFG_PASS      (PION_FFMPEG_WCFG_LIGHT + PION_FFMPEG_LIGHT_CELLS) // 0 = there is one; or 1 or 2 of two
#define PION_FFMPEG_WCFG_CELLS     (PION_FFMPEG_WCFG_PASS + 1)
#define PION_FFMPEG_ACFG_RATE      0
#define PION_FFMPEG_ACFG_CHANNELS  1
#define PION_FFMPEG_ACFG_BITRATE   2
#define PION_FFMPEG_ACFG_TAGS      3
#define PION_FFMPEG_ACFG_FLOAT     4 // the samples given are 32-bit floats
#define PION_FFMPEG_ACFG_CELLS     5
#define PION_FFMPEG_SCFG_TAGS      0
#define PION_FFMPEG_SCFG_CUES      1 // start and end (us) of each follow the cells
#define PION_FFMPEG_SCFG_CELLS     2

// What the output says of itself: `cells` has the numbers of tags and chapters, then start and end (us) of each
// chapter; `text`, `text_len` bytes with all the NULs, holds name and value of each tag, then the title of each
// chapter. Chapters start one after another; one that ends behind the next one's start is cut there. `cover`
// is a JPEG or PNG file, NULL and 0 for none. A container drops the tags and chapters it has no place for.
#define PION_FFMPEG_MCFG_TAGS      0
#define PION_FFMPEG_MCFG_CHAPTERS  1
#define PION_FFMPEG_MCFG_CELLS     2

// Creates (or truncates) `path`. `names` holds NUL-terminated strings one after another: container format, its
// options, video encoder, pixel format, video encoder options, the file of statistics (only with WCFG_PASS), name and
// value of each video tag, then for each
// audio stream its encoder, the encoder's options, name and value of each tag, then for
// each subtitle stream its encoder, name and value of each tag, text and styled text of each cue (as
// pion_ffmpeg_subtitles gives them; the styled one only counts while it says the same as the text). Format, encoders
// and pixel format may be empty: chosen from the file name / container / encoder. Options are a list of `key=value`
// lines. The cues may come in any order; MP4 shows one at a time, so there those that overlap are shown together.
// `names_len` counts all the NULs. With `path` NULL there is no file: `format` has to be given, one that writes a single
// file, without INDEX_FIRST, and pion_ffmpeg_writer_take gives the result, 2 GiB at most. What the encoders or the options refuse is refused before `path` is touched.
int64_t pion_ffmpeg_writer_open(const char *path, int64_t path_len, const char *names, int64_t names_len,
                                const int64_t *cfg, const char *text, int64_t text_len, const int64_t *cells,
                                const uint8_t *cover, int64_t cover_len);
// The same to an address, with `net`, `net_len`, `timeout_ms` and `cancel` as for `reader_open_url`; here the limit is for
// the opening, then for each packet. Without a format RTMP gets FLV, SRT and UDP MPEG-TS, RTSP its own.
int64_t pion_ffmpeg_writer_open_url(const char *url, int64_t url_len, const char *net, int64_t net_len, int32_t timeout_ms,
                                    int64_t cancel, const char *names, int64_t names_len, const int64_t *cfg,
                                    const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                    int64_t cover_len);
// With WCFG_PASS 1 nothing but the statistics is written, by `finish`: `path` is NULL, there are only pictures. With 2
// they are read, and must be of the same pictures and configuration. Both need a bit rate (PION_FFMPEG_E_BAD_ARG) and one
// of the encoders that `passes_of` lists (PION_FFMPEG_E_NO_PASSES). x264 and x265 put a second file beside the one named.
// Encodes one picture of exactly width * height * 4 bytes, or * 8 with WCFG_DEEP. `pts_us` < 0 places it one frame after the last;
// otherwise it goes to the nearest frame slot. Returns 1, or 0 when that slot is already taken (dropped).
int32_t pion_ffmpeg_writer_video(int64_t h, const uint8_t *rgba, int64_t len, int64_t pts_us);
// Encodes interleaved PCM16 that follows the samples before it in audio stream `track` (0 = the first);
// `len` is whole sample frames.
int32_t pion_ffmpeg_writer_audio(int64_t h, int32_t track, const uint8_t *pcm, int64_t len);
// Flushes the encoders, writes the trailer and closes the file. The handle stays until closed.
int32_t pion_ffmpeg_writer_finish(int64_t h);
// Frees the writer. A file that was not finished is left incomplete.
// Once it is finished, what was written instead of a file: how many bytes, and `*out` to free with pion_ffmpeg_free. Only once.
int64_t pion_ffmpeg_writer_take(int64_t h, uint8_t **out);
int32_t pion_ffmpeg_writer_close(int64_t h);

// Output that the program takes while it is made. A call of the writer that finds `max_bytes` or more waiting in it waits
// first, until less does, and fails once nobody took anything for `timeout_ms`. So no more ever waits than that and what
// one call makes, and a thread that takes all there is after each call never waits. BAD_ARG unless both are above 0.
int64_t pion_ffmpeg_outlet_new(int64_t max_bytes, int32_t timeout_ms);
// The next piece: how many bytes, `*out` to free with pion_ffmpeg_free, and in `*kind` one of the numbers below. Waits
// for it at most `timeout_ms` (negative = no limit). 0 is the end of an output that is whole. What was made before a
// failure is given before the failure is told.
#define PION_FFMPEG_PIECE_MORE   0 // what follows on the one before
#define PION_FFMPEG_PIECE_HEADER 1 // everybody needs it first, whenever they come: one piece or several, all at the beginning
#define PION_FFMPEG_PIECE_START  2 // who comes late can go on from here, after the header if there is one
int64_t pion_ffmpeg_outlet_next(int64_t h, int64_t timeout_ms, uint8_t **out, int32_t *kind);
// How many pieces and how many bytes wait, in `out[0]` and `out[1]`.
int32_t pion_ffmpeg_outlet_waiting(int64_t h, int64_t *out);
// Ends every wait on it, on any thread. Its writer then fails with OUTLET_CLOSED, also one that waits for a server.
int32_t pion_ffmpeg_outlet_close(int64_t h);
// `writer_open` into an outlet, which takes one writer ever. The format has to be named, one of mpegts, flv, mp4, mov,
// matroska and webm; MP4 and MOV are written in fragments, a new one at each keyframe, or each second where there are no
// pictures, unless the options say how. BAD_ARG for a first pass and for options that go back in the file.
int64_t pion_ffmpeg_writer_open_outlet(int64_t outlet, const char *names, int64_t names_len, const int64_t *cfg,
                                       const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                       int64_t cover_len);
// One picture (as pion_ffmpeg_writer_video takes it) as a whole file: `format` "jpeg", "png" or "webp" (by libwebp, which
// not every build has). `quality` from 1 to 100; PNG loses nothing whatever it is, and
// keeps 16 bits a colour where `len` is that of such a picture. JPEG leaves out alpha. Returns how
// many bytes, and `*out` to free with pion_ffmpeg_free.
int64_t pion_ffmpeg_encode_image(const uint8_t *rgba, int64_t len, int32_t width, int32_t height, const char *format,
                                 int64_t format_len, int32_t quality, uint8_t **out);

// Filter configuration cells: how many inputs, threads (0 = automatic), how many files, then FIN_CELLS
// for each input.
#define PION_FFMPEG_FCFG_INPUTS  0
#define PION_FFMPEG_FCFG_THREADS 1
#define PION_FFMPEG_FCFG_FILES   2
#define PION_FFMPEG_FCFG_WIDE    3 // what comes out: WIDE_SOUND = as 32-bit floats | WIDE_PICTURES = with 16 bits a
                                   // colour; | CHECK_TEXT = pion_ffmpeg_filter_missing will be asked
#define PION_FFMPEG_FCFG_CELLS   4
#define PION_FFMPEG_FIN_KIND     0 // KIND_VIDEO or KIND_AUDIO
#define PION_FFMPEG_FIN_WIDTH    1
#define PION_FFMPEG_FIN_HEIGHT   2
#define PION_FFMPEG_FIN_FPS_NUM  3
#define PION_FFMPEG_FIN_FPS_DEN  4
#define PION_FFMPEG_FIN_RATE     5
#define PION_FFMPEG_FIN_CHANNELS 6
#define PION_FFMPEG_FIN_WIDE     7 // the samples given are 32-bit floats, the pictures have 16 bits a colour
#define PION_FFMPEG_FIN_CELLS    8
#define PION_FFMPEG_WIDE_SOUND    1
#define PION_FFMPEG_WIDE_PICTURES 2
#define PION_FFMPEG_CHECK_TEXT    4

#define PION_FFMPEG_MAX_INPUTS   64
#define PION_FFMPEG_MAX_OUTPUTS  64
#define PION_FFMPEG_MAX_FILES    1024
#define PION_FFMPEG_MAX_GRAPH    65536 // bytes of a graph description
#define PION_FFMPEG_MAX_FILTERS  1024  // filters in one
// Frames that came out of a graph with several outputs and were not taken. A call that finds more than that in the
// others gives E_OUTPUT_FULL; the one that went past it may have added a few.
#if defined(PION_FFMPEG_TESTING)
#define PION_FFMPEG_FILTER_HELD_BYTES ((int64_t)16 << 20) // so that a test of it takes seconds, not a minute
#else
#define PION_FFMPEG_FILTER_HELD_BYTES ((int64_t)256 << 20)
#endif

// Builds a filter graph from FFmpeg's description language. `names` holds NUL-terminated strings one
// after another: the description, the label of each input ("in" is `[in]` in the description), then the
// path of each file the graph may read, or of a folder for `fontsdir`. Anything else there (a pipe,
// a device) is E_BAD_ARG. A relative path, there or in the description, starts at the folder the program is in now.
// Open inputs of the graph without a label take the inputs no label names, in order. The graph must
// use every input once and leave exactly one output open. Only filters that reach nothing outside
// the graph are allowed (see `ALLOWED` in the source), and those in `READERS` when files are listed. An
// option that names a file to read must name a listed one, however it is written; one that names a file
// to write, or a codec, never may. The rest is E_FILTER_REFUSED before any of the filter's own code runs.
int64_t pion_ffmpeg_filter_open(const char *names, int64_t names_len, const int64_t *cfg);
// The same for a graph with several outputs: behind the files, `names` has the label of each, which gives them their
// numbers. All open ends have to be named, each once, else E_BAD_GRAPH. 0 = one output, which needs no label.
int64_t pion_ffmpeg_filter_open_outputs(const char *names, int64_t names_len, const int64_t *cfg, int32_t outputs);
// info[7]: what comes out: kind, width, height, frame rate num / den (0 = not constant), sample rate,
// channels.
int32_t pion_ffmpeg_filter_output(int64_t h, int64_t *info);
int32_t pion_ffmpeg_filter_output_at(int64_t h, int32_t index, int64_t *info);
// Give one RGBA picture (width * height * 4 bytes, or * 8) / one block of samples to input `index`. Its size, or rate
// and channels, must be the configured ones. `pts_us` UNKNOWN = it follows the one before. Returns 1,
// or 0 when the graph takes nothing more from that input (dropped).
int32_t pion_ffmpeg_filter_video(int64_t h, int32_t index, const uint8_t *rgba, int64_t len, int32_t width,
                                 int32_t height, int64_t pts_us);
// `samples` per channel, 0 = as many as `len` holds; else both have to agree.
int32_t pion_ffmpeg_filter_audio(int64_t h, int32_t index, const uint8_t *pcm, int64_t len, int32_t samples, int32_t rate,
                                 int32_t channels, int64_t pts_us);
// Gives a subtitle as pion_ffmpeg_reader_bitmap does (`rects` of them in `data`) to video input `index`, whose size has to
// be that of its canvas: it is on from `start_us` until `end_us` (UNKNOWN: for good) or the next one. Returns as above.
int32_t pion_ffmpeg_filter_bitmap(int64_t h, int32_t index, const uint8_t *data, int64_t len, int32_t rects, int32_t width,
                                  int32_t height, int64_t start_us, int64_t end_us);
// No more comes to input `index`.
int32_t pion_ffmpeg_filter_end(int64_t h, int32_t index);
// The next frame out, as pion_ffmpeg_reader_next gives it. 0 with info[0] = 0 at the end, or with
// info[0] = -1 when the graph first needs input info[1]. E_NO_FONT in place of the first picture that lacks its
// subtitles because there is no font, and from there on; not with CHECK_TEXT, where pion_ffmpeg_filter_missing says so.
int64_t pion_ffmpeg_filter_next(int64_t h, uint8_t **out, int64_t *info);
// The same of output `index`, whose own end is info[0] = 0. E_OUTPUT_FULL when more than FILTER_HELD_BYTES wait in the
// others: nothing is lost, take those or close them, then go on. With index -1 the next frame of any, the earliest
// that is there, which never fails so: info[FILTER_INFO_OUTPUT] tells which it is of, info[0] = -2 (once) that this
// one ended, info[0] = 0 that all did. Once the graph failed, what waits still comes, then always that error.
#define PION_FFMPEG_FILTER_INFO_OUTPUT 8
#define PION_FFMPEG_FILTER_INFO_CELLS  9
int64_t pion_ffmpeg_filter_next_of(int64_t h, int32_t index, uint8_t **out, int64_t *info);
// The same, but `*out`, sound too, is still on its way: it goes to pion_ffmpeg_reader_picture, exactly once, also after the
// filter was closed.
int64_t pion_ffmpeg_filter_next_late(int64_t h, int32_t index, uint8_t **out, int64_t *info);
// The caller takes nothing more from that output: what waits in it is freed, and what still comes is dropped. FFmpeg
// goes on working for it. Inputs that lead nowhere else then take nothing more.
int32_t pion_ffmpeg_filter_close_output(int64_t h, int32_t index);
// What the filters wrote on the frame that a call gave last, whichever output it was of, as pion_ffmpeg_reader_tags gives tags.
int64_t pion_ffmpeg_filter_notes(int64_t h, uint8_t **out);
// What `subtitles`, `ass` and `drawtext` had to write so far and their fonts have no shapes for, as
// pion_ffmpeg_reader_tags gives tags: the font (of `drawtext` its file), then "c" with the characters, "a" when there
// was no font at all and so every line that uses it is missing, or "u" when it cannot be told what the font has. Needs
// CHECK_TEXT (else E_BAD_ARG). What `subtitles` and `ass` lack only FFmpeg's log says, so whenever they draw the bridge's
// callback takes its place there again, for the whole process, and hands all on to FFmpeg's default one. FFmpeg reads that
// callback without a lock: open something before other threads use FFmpeg, and set none meanwhile. "u" with no font: another
// thread has set one while a picture was made. At most 4096 characters are kept, and 256 fonts.
int64_t pion_ffmpeg_filter_missing(int64_t h, uint8_t **out);
// Which fonts `subtitles` and `ass` drew with so far, as pion_ffmpeg_reader_tags gives tags, but three for each: the name the
// text asks for ("Arial" where it names none), the PostScript name of the font it got, and that one's file, empty when
// it came out of the subtitles or `fontsdir`, and on Windows. A name comes again where characters were taken from another
// font. Heard from FFmpeg's log as well. At most 256.
int64_t pion_ffmpeg_filter_fonts(int64_t h, uint8_t **out);
// Gives an option of a filter another value, from the next frame on that the filter takes. `target` is the filter's name
// ("volume"), its own in the graph ("music" of "volume@music") or both, and has to be that of one filter alone; `option`
// one of those that `COMMANDS` lists (else E_FILTER_REFUSED), or "enable" with filters that have it; `value` as in a graph,
// but not escaped. After an error the filter has the value it had.
int32_t pion_ffmpeg_filter_command(int64_t h, const char *target, int64_t target_len, const char *option, int64_t option_len,
                                   const char *value, int64_t value_len);
int32_t pion_ffmpeg_filter_close(int64_t h);

// ---------------------------------------------------------------------------------------------
// Remuxer: packets copied from one or more inputs into a new file, never decoded
// ---------------------------------------------------------------------------------------------

#define PION_FFMPEG_E_CONTAINER   (-10041) // the output container cannot hold a chosen stream
#define PION_FFMPEG_E_EMPTY       (-10042) // no packet of the input lies in the range, or no cue shows text
#define PION_FFMPEG_E_NO_TIMES    (-10043) // packets without the times a copy needs
#define PION_FFMPEG_E_MP4_ONLY    (-10044) // PION_FFMPEG_CLIP_HIDE or PION_FFMPEG_INDEX_FIRST for another container
#define PION_FFMPEG_E_HIDE_LATER  (-10045) // PION_FFMPEG_CLIP_HIDE for a clip after the first
#define PION_FFMPEG_E_COPY_EDITS  (-10046) // an edit list hides pictures inside the copy that only re-encoding can leave out
#define PION_FFMPEG_E_COPY_KEY    (-10047) // a video shows pictures in the clip, but has no keyframe there to begin with
// Bitstream filters. Right after one of these, `strerror` on the same thread names the filter, the option or the stream.
#define PION_FFMPEG_E_BSF_REFUSED (-10071) // not one of those allowed
#define PION_FFMPEG_E_BSF_MISSING (-10072) // this FFmpeg build has no such one
#define PION_FFMPEG_E_BSF_OPTION  (-10073) // no such option, or not that value
#define PION_FFMPEG_E_BSF_STREAM  (-10074) // no such stream is copied, or the filter does not take it
#define PION_FFMPEG_E_BSF_FAILED  (-10075) // on a packet, or nothing came out of it, or impossible times
// An input cannot follow the first one in one file, because of its ...
#define PION_FFMPEG_E_JOIN_STREAM (-10031) // missing stream
#define PION_FFMPEG_E_JOIN_CODEC  (-10032) // codec or profile
#define PION_FFMPEG_E_JOIN_VIDEO  (-10033) // picture size, pixel format or pixel shape
#define PION_FFMPEG_E_JOIN_COLOR  (-10034) // colour tags
#define PION_FFMPEG_E_JOIN_TURN   (-10035) // rotation
#define PION_FFMPEG_E_JOIN_AUDIO  (-10036) // sample rate, channels or sample format
#define PION_FFMPEG_E_JOIN_HEADER (-10037) // codec headers (extradata)
#define PION_FFMPEG_E_JOIN_OPEN   (-10038) // keyframe: an open GOP's, which leaves old pictures in use

// Which streams to copy.
#define PION_FFMPEG_COPY_ALL   0 // video and audio; subtitles and covers where the container takes them
#define PION_FFMPEG_COPY_VIDEO 1 // video, and covers where the container takes them
#define PION_FFMPEG_COPY_AUDIO 2 // the same for audio
#define PION_FFMPEG_COPY_ONLY  3 // the listed streams of the first input, each of them or an error

// Of the output, MP4 and MOV: the index goes to the beginning, so that a player can start before it has the
// whole file. The last step then writes the file a second time.
#define PION_FFMPEG_INDEX_FIRST 1
// Of the first clip, MP4 and MOV: it is shown from the picture at `start_us` on (sound alone: from exactly
// there). What lies between the keyframe and there stays in the file, and an edit list tells players to skip
// it: this hides nothing from anyone who looks.
#define PION_FFMPEG_CLIP_HIDE 1

// A remuxer to `path`; nothing is created yet. `format` may be empty: the file name decides. `flags`: 0 or
// PION_FFMPEG_INDEX_FIRST.
int64_t pion_ffmpeg_remux_open(const char *path, int64_t path_len, const char *format, int64_t format_len,
                               int32_t which, const int64_t *only, int64_t n_only, int32_t flags);
// The same into an outlet, which it takes as a writer does: with a `format` of those an outlet can be given, and with
// nothing that goes back in a file (`flags` of `remux_open`, PION_FFMPEG_CLIP_HIDE).
int64_t pion_ffmpeg_remux_open_outlet(int64_t outlet, const char *format, int64_t format_len, int32_t which,
                                      const int64_t *only, int64_t n_only);
// Options of the container, a line "name=value" each. Once, before the first input.
int32_t pion_ffmpeg_remux_options(int64_t h, const char *text, int64_t text_len);
// What the output says of itself, as for a writer, instead of the tags, chapters and covers of the inputs; the tags
// of each stream stay. Before the first input. A cover among the listed streams of COPY_ONLY is copied all the same.
int32_t pion_ffmpeg_remux_describe(int64_t h, const char *text, int64_t text_len, const int64_t *cells,
                                   const uint8_t *cover, int64_t cover_len);
// Bitstream filters for the copied packets, `n` times which streams and their filters in FFmpeg's words, each with its
// NUL: "v", "h264_metadata=colour_primaries=9,dump_extra". Streams: "" all, "v" "a" "s" those of a kind, "a:1", "2",
// counted in the output, covers never. The last one that fits a stream counts, one that fits none is E_BSF_STREAM. Once,
// before the first input.
int32_t pion_ffmpeg_remux_bsf(int64_t h, const char *text, int64_t text_len, int64_t n);
// 1: this FFmpeg build has the bitstream filter `name` and it is allowed. 0: not, or a bad name.
int32_t pion_ffmpeg_has_bsf(const char *name, int64_t len);
// What the caller says of the next input or track that is added: `len` bytes, the name of its format (empty: FFmpeg finds
// out) and then names and values of options of FFmpeg's demuxers in turn, each with its NUL:
// "rawvideo\0video_size\0" "640x360\0pixel_format\0yuv420p\0framerate\0" "25\0". Not in the browser build.
int32_t pion_ffmpeg_remux_input(int64_t h, const char *text, int64_t len);
// Appends [start_us, end_us) of a file, or of a copy of `data` when `path` is NULL. `start_us` <= 0 is
// the beginning, `end_us` = UNKNOWN the end. Video starts at the last keyframe shown by `start_us`:
// `*actual_us` is where the copy really starts. `flags`: 0 or PION_FFMPEG_CLIP_HIDE. The input must match the
// first one.
int32_t pion_ffmpeg_remux_add(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                              int64_t start_us, int64_t end_us, int32_t flags, int64_t *actual_us);
// An address as the one and only input, with what `reader_open_url` takes. It is read once, from what comes first: video
// from the first keyframe on. `remux_step` may then wait for the server, up to `timeout_ms`. When it fails for a reason
// of the input's, the output is kept: each further step says the same until `remux_stop`, and the one after that
// finishes the output with what came.
int32_t pion_ffmpeg_remux_add_url(int64_t h, const char *url, int64_t url_len, const char *text, int64_t text_len,
                                  int32_t timeout_ms, int64_t cancel);
// Puts a stream of another file (or of a copy of `data` when `path` is NULL) beside all the clips: sound or
// subtitles, `stream` or with -1 the best sound, else the first subtitles. Its beginning lies `offset_us` behind the
// output's; below 0, that much of it is left out. It ends where the clips do. With `n_tags` > 0 it gets these tags (name
// and value of each, `tags_len` bytes with all the NULs) in place of its own. After the inputs.
int32_t pion_ffmpeg_remux_track(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                int32_t stream, int64_t offset_us, const char *tags, int64_t tags_len, int64_t n_tags);
// What the output gets besides its streams (`pion_ffmpeg_extras_new`): taken over and freed by this call, whatever it
// answers. Once, behind the inputs and tracks. Attachments go in behind those that the inputs brought.
int32_t pion_ffmpeg_remux_extras(int64_t h, void *extras);
// An input or track that breaks off (PION_FFMPEG_E_INPUT_CUT from `remux_add` or `remux_step`, and nothing is written) is
// copied up to its last whole packet instead. Before the first input; not for an address.
int32_t pion_ffmpeg_remux_keep_cut(int64_t h);
// 1: with `keep_cut`, one of them did. Known once `remux_step` says 0.
int32_t pion_ffmpeg_remux_was_cut(int64_t h);
// Creates a temporary file beside the output and writes the header. No input can be added after it.
int32_t pion_ffmpeg_remux_start(int64_t h);
// Copies for about `budget_ms`. 1: more to do; 0: complete, and the file is at its path (replacing one
// that was there); negative: failed, and the temporary file is gone. info[3]: copied and estimated
// whole duration (us), bytes written.
int32_t pion_ffmpeg_remux_step(int64_t h, int32_t budget_ms, int64_t *info);
// The output ends with what is copied by now: the steps after this one finish it, and a wait for the server ends. From
// any thread. E_EMPTY from the step when there is no picture yet (of sound alone: nothing).
int32_t pion_ffmpeg_remux_stop(int64_t h);
// Index in the first input of the output's stream `index`; BAD_ARG past the last.
int32_t pion_ffmpeg_remux_stream(int64_t h, int32_t index);
// Ends a step that runs on another thread at its next packet. Removes the temporary file unless complete.
int32_t pion_ffmpeg_remux_close(int64_t h);

// ---------------------------------------------------------------------------------------------
// From files to files, decoded, filtered and encoded (pion_ffmpeg_transcode.h; not under Emscripten)
// ---------------------------------------------------------------------------------------------

// One is made up of its outputs, its inputs and its graph, then started. Whatever is refused on the way, it takes nothing
// more and has to be closed. `threads` are those of each decoder and of the graph, 0 = as many as FFmpeg likes.
int64_t pion_ffmpeg_transcode_open(int32_t threads);
// The next input, as `remux_add` takes one, but its start and end are kept to the picture and the sample. `input`: as for
// `reader_open_with`.
int32_t pion_ffmpeg_transcode_input(int64_t h, const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                    int64_t start_us, int64_t end_us, int32_t hide, const char *input, int64_t input_len);
// The only input, from an address: `url` to `cancel` as for `remux_add_url`, `input` as above. It is asked once and only read
// forward. A film from its beginning goes in whole; one that is under way starts with its first keyframe, or without
// pictures where it is. When it gives no more for a reason other than its end, `step` works on until all that came is
// encoded, then says that reason each time until `transcode_stop`, and the one after that finishes the outputs.
int32_t pion_ffmpeg_transcode_input_url(int64_t h, const char *url, int64_t url_len, const char *text, int64_t text_len,
                                        int32_t timeout_ms, int64_t cancel, const char *input, int64_t input_len);
// The next output: a file, an outlet, or with WCFG_PASS 1 neither. `names`, `cfg` and the description (`text` to
// `cover_len`) are the writer's, with these differences: a size, rate or channel count of 0 is the input's, one track
// stands for all sound that has none of its own, and what tells of the caller's samples (DEEP, TRANSFER, the light, FLOAT)
// must be 0. `maps`: a filter for its pictures, one for its sound (either may be empty), then the streams it gets, each
// with its NUL: `[name]` of the graph, or `0:v`, `0:a:1`, `0:2`, with `?` behind it when it need not be there. None: all
// that the graph gives, and the best stream of each kind that it does not. Tags and chapters are those of the inputs where
// the description has none, unless `flags` has OUTPUT_UNTAGGED; a tag without a value is left out. `extras` and the outlet are taken over,
// whatever it answers.
#define PION_FFMPEG_OUTPUT_UNTAGGED 1
int32_t pion_ffmpeg_transcode_output(void *extras, int64_t h, const char *path, int64_t path_len, int64_t outlet, const char *names,
                                     int64_t names_len, const int64_t *cfg, const char *maps, int64_t maps_len, const char *text,
                                     int64_t text_len, const int64_t *cells, const uint8_t *cover, int64_t cover_len, int32_t flags);
// Before the start: a letter of `subtitles` or `ass` that no font has ends the film with E_NO_FONT, once it is to be drawn. An
// emoji or another sign does not, nor what a `drawtext` lacks.
int32_t pion_ffmpeg_transcode_want_letters(int64_t h);
// `names`: the graph (may be empty) and `n_files` files it may read, each with its NUL. Refuses what cannot be before
// anything is written.
int32_t pion_ffmpeg_transcode_start(int64_t h, const char *names, int64_t names_len, int32_t n_files);
// Works for about `budget_ms`, answers as `remux_step`, but AVERROR_INVALIDDATA is not the end: a decoder could make
// nothing of a piece of an input, and the next step goes on behind it. Neither is PION_FFMPEG_E_INPUT_CUT: an input breaks off,
// and all that came of it is encoded. Each step says so until `transcode_stop`, and the one after that finishes the outputs.
// info[4]: done and estimated whole duration (us) of the first output, bytes written to all of them, whether it was INPUT_CUT.
int32_t pion_ffmpeg_transcode_step(int64_t h, int32_t budget_ms, int64_t *info);
// The outputs end with what is encoded by now: the next step finishes them. From any thread.
int32_t pion_ffmpeg_transcode_stop(int64_t h);
// What the filters of all graphs had to write so far, as pion_ffmpeg_filter_missing and pion_ffmpeg_filter_fonts tell it, from any
// thread until it is closed. `drawtext` is looked up when a graph is built. Without any font at all `step` fails with E_NO_FONT.
int64_t pion_ffmpeg_transcode_missing(int64_t h, uint8_t **out);
int64_t pion_ffmpeg_transcode_fonts(int64_t h, uint8_t **out);
// Enables hardware-accelerated decoding (and zero-copy GPU scaling/encoding when compatible) for input `index`
// (`-1` = the input added last). `hardware`: 0 = off, 1 = auto (falls back to CPU silently).
int32_t pion_ffmpeg_transcode_set_hardware(int64_t h, int32_t index, int32_t hardware);
// Controls codec/container conformance cropping (`-apply_cropping`) for input `index` (`-1` = last added).
// `apply`: 1 = apply cropping (default), 0 = leave uncropped coded frames intact.
int32_t pion_ffmpeg_transcode_set_cropping(int64_t h, int32_t index, int32_t apply);
// Reports which stages of a transcoder used hardware acceleration: info[4] = {decode, scale, encode, zero_copy} (0 or 1).
int32_t pion_ffmpeg_transcode_hardware(int64_t h, int64_t *info);
// Ends a step that runs on another thread at its next frame. Removes the temporary files unless complete.
int32_t pion_ffmpeg_transcode_close(int64_t h);

// Times (us) of the keyframes of the best video stream shown in [from_us, to_us), ascending, in `*out`
// (free it with pion_ffmpeg_free; NULL for none). `to_us` = UNKNOWN is the end, any other must be above `from_us`. Returns how many.
// With `before` != 0 return only the keyframe needed to decode the picture at `from_us` (or the first
// picture if none is shown yet). An MP4 or MOV edit may hide that keyframe.
int64_t pion_ffmpeg_keyframes(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                              int64_t from_us, int64_t to_us, int32_t before, int64_t **out);

// ---------------------------------------------------------------------------------------------
// How streams are marked, and files inside a file (pion_ffmpeg_streams.h)
// ---------------------------------------------------------------------------------------------

// The names of FFmpeg's dispositions of the reader's stream `index`, each with its NUL, in `*out` (free it with
// pion_ffmpeg_free). Returns their bytes.
int64_t pion_ffmpeg_reader_marks(int64_t h, int32_t index, uint8_t **out);
// The bytes of the attachment that is stream `index`, in `*out` as above; E_ATTACHED_LIMIT when it has more than `most`.
// With `out` NULL only how many there are. E_NO_STREAM when that stream is none.
int64_t pion_ffmpeg_reader_attached(int64_t h, int32_t index, int64_t most, uint8_t **out);

// Dispositions and attachments for one output. NULL: no memory. Belongs to one thread, until `remux_extras` or
// `writer_open_with` takes it.
void *pion_ffmpeg_extras_new(void);
void pion_ffmpeg_extras_free(void *extras);
// `marks` in the words of FFmpeg's `-disposition` ("default+forced", "+dub-default", "0") for the streams `spec`, which is
// read as in pion_ffmpeg_remux_bsf. The last one that fits a stream counts.
int32_t pion_ffmpeg_extras_mark(void *extras, const char *spec, int64_t spec_len, const char *marks, int64_t marks_len);
// `tag` in the words of FFmpeg's `-tag` (a 1..4 character FourCC such as "hvc1" or "XVID", or a 32-bit number such as "0")
// for the streams `spec`. The last one that fits a stream counts.
int32_t pion_ffmpeg_extras_tag(void *extras, const char *spec, int64_t spec_len, const char *tag, int64_t tag_len);
// The codec tag (FourCC) of the reader's stream `index`, NUL-terminated, in `*out` (free it with pion_ffmpeg_free);
// returns 0 with `*out == NULL` when the stream has none.
int64_t pion_ffmpeg_reader_codec_tag(int64_t h, int32_t index, uint8_t **out);
// A copy of `data` as a file of that name. `mime` may be empty for a font whose name ends like one. One with the name and
// the bytes of another is left out.
int32_t pion_ffmpeg_extras_attach(void *extras, const char *name, int64_t name_len, const char *mime, int64_t mime_len,
                                  const uint8_t *data, int64_t len);
// `pion_ffmpeg_writer_open`, or with `net` not NULL `pion_ffmpeg_writer_open_url`, and `extras` (or NULL), which this
// takes over and frees, whatever it answers.
int64_t pion_ffmpeg_writer_open_with(void *extras, const char *path, int64_t path_len, const char *net, int64_t net_len,
                                     int32_t timeout_ms, int64_t cancel, const char *names, int64_t names_len,
                                     const int64_t *cfg, const char *text, int64_t text_len, const int64_t *cells,
                                     const uint8_t *cover, int64_t cover_len);
// `pion_ffmpeg_writer_open_outlet` with `extras` in the same way.
int64_t pion_ffmpeg_writer_open_outlet_with(void *extras, int64_t outlet, const char *names, int64_t names_len, const int64_t *cfg,
                                            const char *text, int64_t text_len, const int64_t *cells, const uint8_t *cover,
                                            int64_t cover_len);

// ---------------------------------------------------------------------------------------------
// Streaming packet and frame inspection (constant memory)
// ---------------------------------------------------------------------------------------------

#define PION_FFMPEG_PKT_FLAG_KEY     1
#define PION_FFMPEG_PKT_FLAG_DISCARD 2
#define PION_FFMPEG_PKT_FLAG_CORRUPT 4

#define PION_FFMPEG_FRM_FLAG_KEY        1
#define PION_FFMPEG_FRM_FLAG_INTERLACED 2
#define PION_FFMPEG_FRM_FLAG_TFF        4
#define PION_FFMPEG_FRM_FLAG_CORRUPT    8

#define PION_FFMPEG_PICT_NONE 0
#define PION_FFMPEG_PICT_I    1
#define PION_FFMPEG_PICT_P    2
#define PION_FFMPEG_PICT_B    3
#define PION_FFMPEG_PICT_S    4
#define PION_FFMPEG_PICT_SI   5
#define PION_FFMPEG_PICT_SP   6
#define PION_FFMPEG_PICT_BI   7

// Opens a streaming packet (`decode == 0`) or frame (`decode == 1`) inspector on `path` (local files
// only) or a copy of `data` when `path` is NULL. `stream` = -1 for all streams, or a specific stream
// index. `start_us` / `end_us` = UNKNOWN for open-ended. `threads` = 0 for automatic (decode only).
int64_t pion_ffmpeg_inspect_open(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                 int32_t decode, int32_t stream, int64_t start_us, int64_t end_us, int32_t threads);
// Same as `pion_ffmpeg_inspect_open`, with optional packed `Input` specification (`input`, `input_len`; 0 = default).
int64_t pion_ffmpeg_inspect_open_input(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len,
                                       int32_t decode, int32_t stream, int64_t start_us, int64_t end_us, int32_t threads,
                                       const char *input, int64_t input_len);
int32_t pion_ffmpeg_inspect_clock(int64_t h, int64_t *start_us);
int32_t pion_ffmpeg_inspect_info(int64_t h, int64_t *info, char *format);
int32_t pion_ffmpeg_inspect_stream(int64_t h, int32_t index, int64_t *info, char *codec, char *pixel_format);
int32_t pion_ffmpeg_inspect_stream_detail(int64_t h, int32_t index, int64_t *level, char *names);
int32_t pion_ffmpeg_inspect_light(int64_t h, int32_t index, int64_t *light);
int64_t pion_ffmpeg_inspect_tags(int64_t h, int32_t index, uint8_t **out);
int64_t pion_ffmpeg_inspect_marks(int64_t h, int32_t index, uint8_t **out);
int64_t pion_ffmpeg_inspect_codec_tag(int64_t h, int32_t index, uint8_t **out);
int64_t pion_ffmpeg_inspect_chapters(int64_t h, uint8_t **out);
int64_t pion_ffmpeg_inspect_programs(int64_t h, uint8_t **out);
// Raw codec extradata (e.g. avcC, hvcC, AudioSpecificConfig) for stream `index`.
// Returns byte length (>= 0) or < 0. When > 0, caller frees `*out` with pion_ffmpeg_free.
int64_t pion_ffmpeg_inspect_codec_data(int64_t h, int32_t index, uint8_t **out);
// Number of packets demuxed so far (approximate under multi-threaded decode) and frames decoded.
int32_t pion_ffmpeg_inspect_counts(int64_t h, int64_t *packets, int64_t *frames);
// Next packet (decode == 0). info[8]: stream, kind, pts_us (or UNKNOWN), dts_us (or UNKNOWN),
// duration_us (or UNKNOWN), size, pos (or UNKNOWN), PION_FFMPEG_PKT_FLAG_*. Returns 1, 0 at end, or < 0.
int32_t pion_ffmpeg_inspect_next_packet(int64_t h, int64_t *info);
// Same as pion_ffmpeg_inspect_next_packet, fetched atomically under one handle lock:
// when `out_data` is non-NULL, copies raw packet bytes (info[5] bytes) to `*out_data` (caller frees with pion_ffmpeg_free);
// when `out_side` and `out_side_count` are non-NULL, packs `*out_side_count` side-data entries as
// `int64_t[2 * count]` (`name_len`, `data_len` pairs) followed by NUL-terminated names and raw data bytes
// into `*out_side` (caller frees with pion_ffmpeg_free).
int32_t pion_ffmpeg_inspect_next_packet_data(int64_t h, int64_t *info, uint8_t **out_data,
                                             uint8_t **out_side, int64_t *out_side_count);
// Next decoded frame (decode == 1). info[11]: stream, kind, pts_us, best_effort_pts_us, duration_us,
// width/sample_rate, height/channels, sar_num/samples, sar_den/0, PION_FFMPEG_PICT_*, PION_FFMPEG_FRM_FLAG_*.
// `names` holds 5 * NAME_CAP bytes: format, color_primaries, color_transfer, color_space, color_range.
// Returns 1, 0 at end, or < 0.
int32_t pion_ffmpeg_inspect_next_frame(int64_t h, int64_t *info, char *names);
// Same as pion_ffmpeg_inspect_next_frame, fetched atomically under one handle lock:
// when `light` is non-NULL, fills PION_FFMPEG_LIGHT_CELLS int64s with per-frame HDR light metadata;
// when `out_side` and `out_side_count` are non-NULL, packs `*out_side_count` side-data entries as
// `int64_t[2 * count]` (`name_len`, `data_len` pairs) followed by NUL-terminated names and raw data bytes
// into `*out_side` (caller frees with pion_ffmpeg_free).
int32_t pion_ffmpeg_inspect_next_frame_ex(int64_t h, int64_t *info, char *names, int64_t *light,
                                          uint8_t **out_side, int64_t *out_side_count);
int32_t pion_ffmpeg_inspect_close(int64_t h);

// Forced keyframes (-force_key_frames) on Writer / Transcoder video outputs.
#define PION_FFMPEG_KF_AUTO 0
#define PION_FFMPEG_KF_EVERY 1
#define PION_FFMPEG_KF_AT 2
#define PION_FFMPEG_KF_SOURCE 3
#define PION_FFMPEG_MAX_KEYFRAMES 65536

int32_t pion_ffmpeg_extras_keyframes(void *extras, int32_t mode, int64_t interval_us, const int64_t *times_us,
                                     int64_t n_times);

// Display rotation (0 / 90 / 180 / 270, or -1 to keep) and horizontal mirroring (0 / 1, or -1 to keep)
// for stream copy (Remuxer and Transcoder copy).
int32_t pion_ffmpeg_extras_display(void *extras, int32_t rotation, int32_t mirrored);

#ifdef __cplusplus
}
#endif

#endif
