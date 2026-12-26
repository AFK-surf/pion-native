# Working on `packages/ffmpeg` (for agents)

These rules come on top of those in the `AGENTS.md` at the root of the repository. The build for the browser has its own rules in `web/AGENTS.md`. Those of `native/pion_ffmpeg_device.h` and `native/pion_ffmpeg_clock.h` stand with the package that uses them, in `packages/ffmpeg_devices/AGENTS.md`. How the blocks of the READMEs and `API.md` are checked stands under "Documents" in `packages/aio/AGENTS.md`.

## FFmpeg (`packages/ffmpeg`) model

### Every change

- After a change to a public item or its comment, in `ffmpeg_stream` too, write API.md anew (`pionc run packages/aio/e2e/docs -- write`), and change README.md and README.zh.md together, those of `web/` too.
- `OPTIONS.md` and `OPTIONS.zh.md` have a row for every option that `ffmpeg`, `ffprobe` and `ffplay` have of their own. A change that makes one possible, or does it in another way, changes its row in both, and the lines in `e2e/options/src/main.pion` under the command that does the same; then run `sh packages/ffmpeg/e2e/options/compare.sh -the_option` (all of them take 3 minutes, too long for CI). For a new version of FFmpeg `e2e/options/lists.sh` makes the list, and `pionc run packages/aio/e2e/docs` names what has no row yet.
- Readers, writers and filters share one table of the Opus packed-state handles (kind checked when pinned, `conn_lock` around every FFmpeg call, never held while taking `g_table_lock`; `close` drains, then frees outside every lock).
- A program gets the FFmpeg of `bundled/` that `[prebuilt.default.*]` in `pion.toml` pins, or with `prebuilt = "none"` the system's, 5.1 or later (`ffmpeg-oldest.yml` runs the C tests on 5.1). It is not a workspace member: `pionc test .` must keep working without a download. Linux CI runs both by path: ours in `pionc test packages/ffmpeg` and the packages on top of it, the system's in `scripts/c-suite.sh` (left out where pkg-config finds none, an error on Linux CI), `e2e/net`, `e2e/transcode` and `ffmpeg_devices`.
- Two FFmpegs in one program must not link: `PION_FFMPEG_SAME_BUILD` (`native/pion_ffmpeg_build.h`) names a symbol by the build whose headers were compiled, in a constructor (the linker drops functions nobody calls, with what they lack), so `ffmpeg_devices` beside ours fails with the line that helps in the symbol's name (`ffmpeg_twice` in `scripts/ci-tests.sh`). So `ffmpeg_devices` never gets a table `default` of its own.
- Whatever ours lacks and the system's may have is refused with the line that changes to it (`PION_FFMPEG_ELSEWHERE`), never with FFmpeg's bare word.
- Keep the bridge compiling without a deprecation warning from FFmpeg 5.1 to the newest release: guard by `LIB*_VERSION_INT`, and keep the versions in one helper each (`SUPPORTED`, `stream_rotation`, `frame_ticks`).
- `pion.toml` searches the system's directories after all others (`-isystem`, `flags` instead of `search_paths`), because a dependency's search paths come before the program's: keep it so in every package here (`zstd` too), or a program that brings its own links the system's.
- Every call that opens something starts with `begin`, which refuses libraries of another major version than the headers (`pion_ffmpeg_version_test.c`; nothing in the browser build).
- Statuses are AVERROR codes unchanged, or the bridge's from -10001 down.
- Nothing is printed unless the program asks for it, so an error may never have its reason in the log alone. What is ours to say goes through `why_says` (or `bsf_says`, which is remembered longer), never `av_log`; a call of FFmpeg whose error says too little is wrapped in `WHY`, for which `hear_log` keeps the first error that FFmpeg logs in this thread, and `why_is` hands it on to a status of ours. `begin` and `acquire` forget it, so that it never explains a later error; a thread of our own hands it over with its status (`transcode_t.why`). Nothing of a connection is kept, since an address may hold a key.

### Reading

- Inputs are untrusted: a path becomes `file:<path>` with `protocol_whitelist=file`, bytes get a whitelist that matches no protocol, both a `format_whitelist` without what gets round that (`is_kept_out`: DASH before FFmpeg 8.0, AviSynth always; it is a list of the rest because FFmpeg hands it on to the files that a file names), and the decoded frame (never the container) sizes every output, under `PION_FFMPEG_MAX_PIXELS`.
- A film in memory is a copy of the reader's own or, with `reader_open_kept`, bytes that stay the caller's. `let_go` gives them back once: as the last thing the reader does, or at once when it could not be opened. `Reader::open_imm` keeps an `ImmBytes` that way, never the view it is given, which may lie on the caller's stack. `pion_ffmpeg_imm.c` is the one file that calls Pion's runtime, since the C tests and the browser have the bridge without one; `pion_ffmpeg_imm_test.h` plays that runtime.
- A seek must land on a keyframe at or before the target: containers without an index (MPEG-TS) do not by themselves, so `go_to` looks at the packets that come and goes further back until it does; the reader then drops frames that end by the target, so the next picture is the one shown there.
- `shown_as` is the one place that knows how a picture is turned and stretched, for `upright` (the frames and what `info` says of them) and for what a surface says of itself; `upright` stays off by default, since programs turn by `rotation` themselves. `uprightSize` in `web/src/edit.js` is the same rule for the browser, and one list of shapes holds both (`test_shapes`, `SHAPES` in `web/test/engine.test.mjs`): change them together.
- What an encoder put before the beginning of a sound is left out with the very first packet of the stream and with no other (`take_delay`, `send_sound`): the decoder does not know of it, since it would leave out as much of whatever comes first behind a seek. That packet is known by what it is, its place in the file and its time, both the same as when it came first (`is_first`), never by when it comes: what is left out may be as long as a packet, and then the second one starts where the sound does. The place alone would not do: all packets of a page of Ogg have the same one, and with HLS the places begin anew behind each seek. A seek throws away what FFmpeg has read, the first packets too, so whoever puts the demuxer of a reader elsewhere calls `before_seek` first, which looks for them. Of a sound that FFmpeg had not met by then the first packet is not known any more, and what lies before its beginning is heard. When it is more than a packet holds, a decoder may have some of it still to leave out as the reader goes elsewhere, and FFmpeg's flush lets it do so there: then a new decoder takes its place (`owes`). How many samples it is, FFmpeg says in another place with each version: for Opus always in its header, for all sound in the decoder with 8.1 and 9.0, and in Matroska from 8.1 on in the demuxer, which leaves them out itself, but only until the first seek. So run the four tests `test_delay*` with a new one. Nothing gives a decoder of a reader sound but `send_sound`, the browser's engine with its own loops included, and whoever passes over a packet of sound shows it to `is_first`, or the next one is taken for the first. The transcoder keeps to the `ffmpeg` command, which loses sound there (`-ss`).
- Matroska goes by one stream, that of the pictures or else the first sound, and before its first keyframe it passes over what the file has of the others. So the sound whose first keyframe lies first in the file leads the way to the beginning, from its very first packet (`lead_of`), and nothing is passed over that FFmpeg would have given: `test_delay` compares the samples. Where that is, only the index of a stream tells, never its `start_time`: FFmpeg gives a stream that it did not meet when it opened the file (it looks at 5 s) the start of the file, and from 8.1 on it leaves out what the encoder put before the sound.
- HDR as SDR goes by tables (`tone_t`) that `setup_tone` makes anew only when the stream says something else. Our own loops use them as they make the colours (`rgba_to_sdr`); for what swscale converts, and for 16 bits, `to_sdr` works on its RGBA of 16 bits. `test_hdr` holds what comes out against numbers worked out apart from the code (BT.2100, BT.2390), so change those only with the formulas.
- Times from a file can be anything: they go through `near_us` / `clamp_us` (at most `FAR_US`, 2^60 us) before any sum, and a container that starts beyond it is refused (`test_far_times` under UBSan); so do those given to a filter and those it makes (`test_filter_times`).

### Writing

- The writer opens its encoders and sets the container's options (`set_container`) before the file, so a refused configuration neither creates nor truncates anything; new parts of `WriterConfig` keep to that.
- `decoder_t` and `encoder_t` hold everything of one stream, the resampler too: there may be several of sound.
- What a file says goes through `put_text`, since Pion strings are UTF-8.
- Tags, chapters and the cover a caller gives go through `check_about` and `describe`, for the writer and the remuxer alike; `cover_place` is the one list of containers that really write a cover (FFmpeg takes one for MOV and drops it without a word), and the cover's stream comes behind all others, whose numbers it must not move.
- `ReadOptions` and `StreamInfo` are `Send`: lists in them are `ImmArray`.
- Text of subtitles is FFmpeg's own form of an ASS line between all functions (`put_plain`, `put_escaped`, `decoded_text`, `script_text`, `put_line` say how it differs from plain text, from a script and from what WebVTT's decoder gives); `settle_cues` gives the cues read their final times, once all are known; the writer encodes its cues before the file is created, refuses every encoder but those of the four text formats (others read a rectangle's bitmap) and writes a cue just before the first packet of its time (`write_cues`): all at once they would leave the interleaver after 10 s.
- JPEG and WebP know one matrix only, BT.601, at every size.

### Connections

- FFmpeg connects only for `reader_open_url`, `writer_open_url`, `remux_add_url` and `transcode_input_url` (`net_t`, left out under Emscripten), and all it may use is one list, `SCHEMES` saying what can be on it. FFmpeg does not hand that list on everywhere, so whatever goes past it is refused before it starts (`check_outputs` for `tee`, `opens_by_asking`, `stays_local`, `check_dash`, `left_out`, `NET_UNGUARDED`; `fifo` in every shape, since it opens outputs in a thread of its own, whose log nobody masks): with a new version, read every demuxer and muxer that opens things itself again.
- A writer to a file has a list too, `file,crypto`.
- Certificates are checked or the call is refused (`unverified`), never quietly not.
- Which output of `tee` failed only FFmpeg's log says (`hear_tee`), so its words belong to what is read with a new version; and one that writes no trailer keeps its outputs for ever (`tee_open`).
- While such a call runs, whatever is logged or answered names a server only as far as its port (`mask_line`, `name_output`): the rest may be a key.
- A call that waits is bounded and ended by `net_is_over` alone, and the first reason counts (`net_fail`); it stays the answer of a reader through `lost`.
- `pion_ffmpeg_net_test.c` plays the servers, over TCP only; SRT is in `e2e/net`, which runs last in CI, since it sends UDP.

### Feeds, parts and bells

- An input that the program fetches itself is a feed (`feed_t`, slot kind 5, left out under Emscripten). It is held by its handle and by its reader, and its `lock` is a leaf.
- Calls on a feed only pin it, since `feed_next` waits in there; so `feed_close` and `reader_close` end the feed before they drain.
- The reader waits in `feed_get` alone, never without the timeout; what it could not get is kept in `lost`, and every call that reads has to look there before it believes FFmpeg, whose demuxers take a failed read for the end.
- Parts (`parts_t`, slot kind 7) are the same for bytes that only go forward, in pieces: nothing is asked for, and the lock is that of their bell (`bell_t`, kind 6), a leaf too, which several parts and the threads that serve them share. `parts_close`, `bell_close` and `reader_close` end the wait before they drain.
- FFmpeg's demuxers go back a few bytes also in an input that cannot seek, within its buffer: for parts this has a `max_packet_size`, or a piece that ends within the description of an MP4 loses it.
- Every limit counts by `now_us`, never by `av_gettime_relative`: that is the time of day in an FFmpeg built without `clock_gettime`, as ours for Windows is, and somebody may set it.
- A bell counts its rings and a wait names the count it has heard, so none is lost between two waits.
- `examples/remote` connects to the address it has checked, never to the name again: keep that.

### Formats of sound and pictures

- Sound the caller sees is `s16` or `flt` (`format_of`, `bytes_of`), chosen for each reader, track, filter input and filter output; pictures likewise RGBA of 8 or 16 bits (`rgba_of`, `pixel_of`). With 16, swscale takes 65280 for the white of limited range and leaves the low bits of other formats empty (`white_of`; `opaque_of` for the alpha, which has no limited range): what comes from it goes through `stretch`, what the writer gives it is `squeezed`, and `test_hdr` and `test_deep_color` hold both against known numbers.
- How bright an HDR film gets is one row of numbers (`PION_FFMPEG_LIGHT_*`) between all functions: a reader takes it from the container and then from each picture that says something itself (`put_light`), a writer gives it to the encoder before it opens and to the stream after (`say_light`), since opening fills the stream's parameters anew.
- Two passes: only encoders of `passes_of`, since others take FFmpeg's flags without a word and encode as ever; a first pass (`measured`) muxes nothing, and its file is opened with the encoder, not at the end of an hour of work.
- Pictures of a variable rate have times by a clock of their own (`fine_clock`). An encoder of `counts_pictures` gets numbers instead, and `encode` puts the times back: FFmpeg's rate control takes a pts for the number of the picture.
- A GIF goes through a graph of fixed filters (`open_palette`), which gives the last picture only at the end.
- A writer with no path collects in memory (`in_memory`): it refuses what opens files of its own (`AVFMT_NOFILE`) or reads the output again.

### Devices for decoding and encoding

- A decoder is only offered a device (`offer_device`): FFmpeg's own `get_format` takes it where it can do the stream and falls back by itself, so no failure of a device may become one of `open`. One that fails later is replaced by a software decoder (`leave_device`), which gets the packets since the last keyframe again (`kept`): never seek for that, since the sound goes on and a feed may not go back; the number of its packet, which every picture carries (`packet_of`), says which ones the caller has, never its time.
- `PION_FFMPEG_TESTING` (C test builds only) has a device fail where the test says, a pretended one where there is none.
- `fetch` is the one place where a picture leaves a device's memory, and only for pictures that are given as RGBA. It leaves the edge on for a reader with `uncut`, whose caller cuts it off.
- What a stream cuts off at the left or the top is easily left there. FFmpeg's own decoder keeps some of it at the left without `AV_CODEC_FLAG_UNALIGNED`; of a picture in a device's memory FFmpeg cuts the right and the bottom only, so `fetch` cuts the rest; and VideoToolbox gives the part from the corner on and says nothing. So a film like that (`begins_inside`, out of the headers of H.264 and HEVC) is not offered to VideoToolbox, and is taken from it when a header on the way says so (`unfit`). Any of its sequence parameter sets counts, not only the first: which one is used only the slices say. `test_cut_edges` compares with the same place of the uncut film: a size that is right proves nothing.
- An encoder with no software pixel format gets its pictures through `use_device` (upload to the default device's surfaces); the C test runs that path with VideoToolbox, and with VAAPI only where a device exists (it prints `skipped` otherwise).

### Tests

- The C tests are rows of `TESTS` in `pion_ffmpeg_test.c`: ThreadSanitizer leaves out those marked `ONE_THREAD`, which the plain build checks by counting every thread that is started, FFmpeg's too, so leave the mark off when in doubt; `scripts/c-suite.sh` runs each build in several processes side by side, so a test makes the files it reads, unless a row marked `MAKES_FILES` does.
- What the Linux job runs out of is processor time, which the three builds of the suite share (`pion_ffmpeg_share_test.h`). Of a long row of combinations one build has all: ASan (`takes(ASAN, ..)`) where inputs are damaged or break off, since only it and UBSan see what becomes of the memory then, ThreadSanitizer (`takes(TSAN, ..)`) where threads meet, the plain one (`takes(PLAIN, ..)`) where results are compared; the other two take every `n`th, each its own. Of a race that is tried again and again each has a third (`has_try`), so never in a row marked `ONE_THREAD`: the tests stop there. Of the three only ASan has several of FFmpeg's threads (`THREADS`), since the plain one counts them, so what is tried with several is ASan's to do in all its combinations (`takes_threads`): with `takes(PLAIN, ..)` most of them are nobody's. A build by itself, without `PION_FFMPEG_THREE_BUILDS`, has everything: so do those on Windows, on a Mac, with FFmpeg 5.1 and by hand.
- Tests use only FFmpeg's own encoders (`ffv1`, `mpeg4`, `mpeg2video`, `aac`, `mp2`, `pcm_s16le`, `flac`, `alac`, `vorbis`, `dca`), never `libx264`, and only filters an LGPL build has (`eq` is GPL). `ffmpeg-windows.yml` runs them with the slim build, so one that needs a filter outside `SLIM_FILTERS` (`bundled/build.sh`) says `skipped` there.
- `sh bench/against.sh FILM` compares the package with the `ffmpeg` command, job by job, over the same libraries: run it with `--only` the jobs a change is about, before and after. No CI job does.
- No CI machine has a card of NVIDIA: after a change to devices or to the clock of a variable rate, run the C test and `pion_ffmpeg_cuda_test.c`, which breaks the card for real, by hand on one. FFmpeg before 9 hides a failed copy from such a card, and gives pictures of an odd size wrong: `copy_from_cuda` is there for both.

### Filter graphs

- A filter graph is parsed and built by the bridge itself, never by `avfilter_graph_parse*` (which runs each filter's init as it reads): every filter must be in `ALLOWED` (or `READERS`, once the caller lists files) and every option that names a file or a codec in `FILE_OPTIONS`, asked with the name FFmpeg found and before that init.
- An option to read a file is allowed only for a listed one and gets the path of the list, never the one of the description. A relative path of the list is made absolute once, when the list is read (`full_path`), and one in the description that is word for word in the list means that file: a transcoder builds its graphs later, when the program may be in another folder. The last name is kept as it was written, since `lut3d` goes by how it ends. The list takes only regular files and, for `fontsdir` (`USE_DIR`), folders (`check_file`: a pipe would block, a device never ends); one that libavformat opens (`USE_MEDIA`) needs a format of `SINGLE_FILE_FORMATS` too, since `subtitles` opens with no protocol whitelist; one to write, or that picks a codec by name (it may be one of a device), is always refused.
- The model of `arnndn` (`USE_MODEL`) goes through `check_model` first: FFmpeg before 9.1 does not check that its layers fit and reads out of bounds.
- `check_loops` refuses every cycle before `avfilter_graph_config` (FFmpeg refuses only some; `amix` and `acrossfade` hang or eat memory), and `PION_FFMPEG_MAX_FILTERS` bounds FFmpeg's recursion along a chain, which has to fit a thread with a 512 KiB stack.
- A graph with named outputs never leaves a frame in a sink of FFmpeg, which keeps them without a limit: after each frame asked of one sink `run_output` takes what lies in all of them, also after an error, into `held`, where it is counted.
- A filter like `loudnorm` takes only a little each time it is asked for a frame, and the rest piles up before it, so before an input is asked for, every output has to be `dry`, those that nobody takes from too (`next_output`); one that no input feeds goes only as far as the inputs, and one that never runs dry (`loop`) has `AHEAD_MOST`.
- An input that leads only to outputs that are done is ended for FFmpeg as well (`end_inputs`), or a filter behind it goes on waiting.
- The one output without a name keeps its direct way (`next_of_one`).
- The memory of pictures stays within the package: the system clears each block that it gives, page by page, which costs more than many a filter. Those sent to a graph lie in blocks of their input (`picture_memory`), those that swscale makes in blocks of the reader (`scale_picture`). What comes out, of a graph as of a reader, is a `late_t` until it is copied, once and straight into the memory of the `Bytes` (`take_late`); it holds all it needs, since another thread may go on with the graph or close it meanwhile (`test_filter_late`, `test_rgba_late_scaled`). Change neither side alone: glibc keeps freed memory only up to twice the largest block that it has seen freed, so with one large block less for each picture the others were new every time, and a graph that puts four pictures into one took nearly twice as long. `test_late_pages` counts the new pages, of a graph and of a reader.
- A filter goes on the list only after its source was read for files, devices, codecs by name, code, commands to other filters and sleeps (`av_usleep`), in every supported version; `test_filter_files` walks the options of all allowed filters of the linked build, sub-options and dictionaries too, and fails on one that sounds like any of these and is not refused.

### The builds of `bundled/`

- FFmpeg without x264 takes MPEG-4 Part 2 for MP4, MOV and Matroska when nobody names an encoder: `or_h264` puts the system's H.264 or OpenH264 in its place, for the writer and the transcoder alike. What they get without a `bit_rate` (`usual_bits`, `set_usual_rate`, `set_openh264`) was set by VMAF against x264's defaults on three films, and the table in the READMEs says what came out: measure again after a change to any of them, or with a new OpenH264.
- `h264_mf` is only taken where it opens, since Windows Server and the N editions may lack Media Foundation.
- `h264_mf`, and VideoToolbox on Macs with Apple's processor (FFmpeg allows it nowhere else), without a `bit_rate` keep to a quality: at one bit rate it spends the same on every picture, whatever it shows, and films with much movement come out far worse.
- The chip of a Mac takes H.264 up to 4096 either way, and a virtual machine may have none. FFmpeg then only fails, so `or_in_software` opens an encoder of that size to see, and lets Apple's software in where that fails, which knows no quality, only a rate. A caller's `allow_sw` or `require_sw` stays as it is, but a quality that we set ourselves (`set_usual_rate`) never may be what keeps it from opening.
- OpenH264 takes no more pixels than 4096x2304 has, in whole blocks of 16, and nothing below 16x16, which it says only at the first picture (`check_size`). `h264_mf` takes up to 8192x4320, and nothing of 32 pixels or fewer either way: so on Windows Server 2022, 2025 and Windows 11, others were not tried. `refused` says so, with what else there is. After a change to any of this run `test_large_h264` and `test_usual_bits` on a real Mac and on one without the chip.
- TLS is the system's: SecureTransport on Apple's systems, Schannel on Windows, none on Linux and Android. `build.sh` changes one line of FFmpeg's `tls_securetransport.c`, or `ca_file` is refused there. For the servers of its tests SecureTransport takes only RSA keys as `RSA PRIVATE KEY`, and as a client no certificate for longer than 825 days: `make_certificates` in the net test makes such ones.
- The archives lie on a prerelease of this repository, `ffmpeg-bundled-<FFmpeg>-<n>`; `prebuilt.tsv` and the tables of `pion.toml` name the same (`ffmpeg_pinned` in `scripts/ci-tests.sh` compares). Never change one that is published: make the next `<n>`.
- Those for Windows are `.tar.gz`: `pionc` unpacks with `System32\tar.exe`, which on Windows Server 2022 reads gzip but no xz. `ffmpeg-windows.yml` has that one unpack them all, so its job stays on `windows-2022`.
- `bundled/` builds the FFmpeg a program ships itself; every source is pinned by SHA-256 in `sources.tsv`, and no binary is in the repository. All are LGPL but `full-gpl` (`--enable-gpl`, x264, x265), which a program gets only by writing `prebuilt = "gpl"`: whatever offers it, an error or a README, says in the same place that the program has to be GPL then. Never `--enable-nonfree`.
- What `prebuilt = "text"` and `"gpl"` have beyond the default stands in `PION_FFMPEG_TEXT_HAS` and `PION_FFMPEG_GPL_HAS` (`native/pion_ffmpeg_build.h`), so that an error names the build that has what is missing (`elsewhere`). `test_elsewhere` holds both lists against the build it is linked with: run it with all of them after a change to `ALLOWED` or with a new FFmpeg.
- With x264 in the build FFmpeg takes it for H.264 by itself, on every system, so a test that is about another encoder names it or asks what is there.
- `full` and `slim-av1` encode AV1 with SVT-AV1 (`build_svtav1`), `slim` does not, and all decode it.
- FFmpeg only warns of an entry of `svtav1-params` that is wrong; `strict_svt` makes that an error.
- SVT-AV1 1.4 never comes back from its end when it got no picture, so `close_encoder` gives it one (`feed_svt`); an end sent before it is no way out, since that makes other cases hang.
- SVT-AV1 4 writes beyond its memory for tiny pictures, which `open_video` refuses, and `build_svtav1` makes the two buffers larger that are too small in 4.3.0: with a new version look whether that is still needed, and run it over many sizes under AddressSanitizer and with a page nobody may touch behind each block, since its assembly is not seen by the former.
- `NO_CODEC` is answered through `no_decoder` / `no_encoder` alone, which name what is missing and, for AV1, the build that has it: change those words with the names of the flavours.
- Its `-text` flavours add libass, FreeType, HarfBuzz, FriBidi and libunibreak to `avfilter` (`build_text`), and the others must not change by a byte for it: nothing of theirs goes into the shared options.
- The fonts are the system's. DirectWrite and Core Text name them; for Apple's systems `libass.patch` leaves out those that FreeType cannot draw (PingFang), and those only offered for download, since asking for one opens a window and waits. On Linux nothing is linked: `shims/fontconfig.c` opens the system's fontconfig, and where that or its configuration is missing `shims/ass_folders.c` goes through the folders. On Android there is only `fontsdir`.
- No error and no test on one system tells when this is wrong: Linux drew nothing and macOS boxes for as long as nobody looked. So `ffmpeg-text.yml` draws two Chinese characters on all three systems and looks whether the picture shows them (`e2e/text`). It runs when the archives change; after a change to what is said here, and with a new libass, run it first with the new archives.
- libass leaves the text out when there is no font at all, and FFmpeg calls that a success. Here it is `NO_FONT`, which every way that gives out a picture answers instead of it (`is_fontless`, in the transcoder `filter_thread`), also where the end comes along with that picture: ask for it before `is_done`. Only a filter with `check_text` goes on, whose `missing_text` says it.
- FFmpeg calls it a success too when a font lacks the characters. `hear_ass` reads that, and which fonts were taken, out of what libass logs while it draws, in the thread that asks for the picture (`t_lost`), and `look_up` finds the text of a `drawtext` in the table of its font file, whose bytes are untrusted. What cannot be told is `Unknown`, never nothing: a table that is not whole (`is_cmap_whole`, by FreeType's rules), a log callback that another thread sets while a picture is made (`text_heard`). Every call that makes a graph run goes through `HEAR`, which puts ours back first; pushing into a graph makes it run as well.
- `transcode` in one line and `measure` make `NO_FONT` of a letter that no font has (`want_letters`, `lost_letters`), at the picture that is to show it. The list has what is no letter (`is_sign`), and all else is one, so that a script which Unicode gets later is as well. An accent of its own is none where HarfBuzz makes one shape of it and its letter, which only the picture shows (`is_accent`, `will_draw`; `test_fonts_accent`). What a `drawtext` lacks never counts, since whoever wrote it named the font (`chosen`).
- The wording is libass's own: `test_missing` holds what is said against the pictures, with a font it makes itself, so run it with every libass that is new.
- `test_chinese` looks at the pictures of a real font, which has to be named (`PION_FFMPEG_TEST_FONT`, `PION_FFMPEG_TEST_FONT_NAME`).
- `shims/va.c` lists the libva functions that not every system has and what FFmpeg does without each: go through it when FFmpeg or that list changes. After a change there run `sh packages/ffmpeg/bundled/test.sh <target> <flavor> <archive>`. No CI job builds it, since that takes longer than 3 minutes: `ffmpeg-windows.yml` downloads the slim Windows archive that `prebuilt.tsv` pins and encodes H.264 through Media Foundation in software, and with a build that has `libavdevice` it reads the screen; the test that asks for an encoder by `PION_FFMPEG_TEST_ENCODER` fails when it is missing.

## FFmpeg pictures as RGBA (`packages/ffmpeg/native/pion_ffmpeg_rgba.h`)

- a part of `pion_ffmpeg.c`, included at its top; tests in `pion_ffmpeg_rgba_test.h`, which compare with the formulas in double precision and with swscale: never slower for a worse picture, nor the other way round.
- It makes RGBA of 8 bits out of what `rgba_can` says; swscale does the rest, and scales first where the size changes, into 4:4:4 or grey of 16 bits.
- Grey is of limited range only where the picture says so, and what the writer makes of it says that it is full (`is_grey`, `test_rgba_grey_film`). swscale takes all grey for full unless it is told otherwise, and that of 8 bits at its own size whatever it is told, which is why our loops have it. The `ffmpeg` command converts no range of grey, so none of this may reach the transcoder.
- `xyz12` is no YUV (`is_xyz`, `test_rgba_xyz`): swscale makes RGB of it by itself, and a matrix that it is given comes on top.
- What a supported swscale cannot read in pairs of U and V gets a plane for each first (`apart_format`, for pictures of 16 bits too). `test_rgba_left` and `test_rgba_pairs` go through every format of the linked FFmpeg, so run them with each new version: one that is new may look like YUV and be none (`xyzp12`).
- The loops are written once, at the end of the file, for vectors that the file names before it includes itself: plain C, SSE2, AVX2 (picked at run time by `__builtin_cpu_supports`, never `ifunc`) and NEON. All give the same bytes (`test_rgba_exact`), since sums are exact in 32 bits and each pass rounds once.
- HDR as SDR is four more loops over blocks of 256 pixels, and between them looking up in tables, one number at a time: AVX2's gather is slower on the processors it was measured on. These loops count in floats, so for the same bytes everywhere each sum is a statement of its own, which clang then does not join with a product. A `tone_t` is never changed once it is filled: pictures on their way share it with the reader, by count (`test_rgba_late_hdr`).
- A picture that is shown turned (`upright`) is made in strips of `RGBA_STRIP` rows, each turned at once into the caller's memory, so it may come late like any other (`rgba_run`, `test_rgba_turned`). A strip becomes one line of the cache in each row that comes out: with another number measure pictures of 3840 x 2160 again. Only what swscale makes, all pictures of 16 bits among it, is made whole and turned then (`turn_picture`).
- They write only into the caller's rows, no byte behind them: `Reader` hands over the memory of a `Bytes`. A picture on its way there is a `late_t`, which holds all it needs, since another thread may read on or close meanwhile (`test_rgba_late`). Its converter is lent, and goes back only to its own reader (`owner`) and only if that has asked for no other since (`rgba_made`), not even one it did not get (`test_rgba_late_change`).
- The memory of a picture is the caller's alone: `Reader` never keeps a reference to one it gave out, or `take_imm` would copy it and a count be changed by two threads. Above 16 MiB, where the runtime does not keep blocks, `ask_for_large_pages` makes new memory cheap on Linux.

## FFmpeg pictures that stay in a device's memory (`packages/ffmpeg/native/pion_ffmpeg_surface.h`)

- slot kind 14, a part of `pion_ffmpeg.c`, included once at its end but not in the browser's build; tests in `pion_ffmpeg_surface_test.h`, the Pion side in `src/surface.pion`.
- `stays` alone decides which picture stays where it is; every other one goes through `fetch` and becomes RGBA as ever. The pictures of another system get a lender of their own beside `with_pixel_buffer`.
- `with_pixel_buffer` is the written exception to "never expose raw pointers": the pointer is lent for one call, inside a type whose field is private and null afterwards.
- A surface takes along all that its reader knows of the picture (`give_surface`), since the reader may be closed before it. `surface_rgba` makes RGBA of that through `give_video`, with a stand-in for the reader, and the tests hold it against the RGBA of a real one to the last bit: whatever `setup_sws` asks of a reader from now on has to go along too.
- Calls on a surface only pin it, for as long as they take to hold the picture themselves. So `close` waits for no caller, and may come from within the call that has the picture on loan.
- A surface counts until it is closed, by one reference to `held` that is let go after the picture. Never count the references to the picture instead: those are its users, and one picture lent twice counted as three.
- When there is no room the picture stays in `r->frame` (`waits`) and the call says `SURFACES_HELD`: never give RGBA in its place. Whoever puts the reader elsewhere calls `forget_place`.
- `label` says on the picture how RGBA is made of it (`transfer_of`, `matrix_of`, `matrix_or_default`), so change them together. FFmpeg says only what the stream says of itself, and never how bright HDR gets; before 7.1 it also leaves the colour space there that the system guessed, BT.709 even for HDR.
- The tests run on a pretended device wherever there is no real one. A real one CI has only on its Mac, for the plain build with our own FFmpeg. So after a change run the rows `surface*` on a Mac with ASan, with TSan, and with the oldest FFmpeg, whose pictures say less.

## FFmpeg picture subtitles (`packages/ffmpeg/native/pion_ffmpeg_subs.h`)

- a part of `pion_ffmpeg.c`, included once at its end, with tests in `pion_ffmpeg_subs_test.h` and the Pion side in `src/subs.pion`; a new feature gets files of its own like these, and the main file only the wiring.
- A reader that has `bitmaps` decodes nothing else, and is never one that reads from the network.
- Its input is a row of sets, each of which replaces all before it, so `now` waits for the next one to know its end.
- FFmpeg's decoders pass over damage without a word: `look_pgs`, `look_dvb` and `spu_size` look at the segments themselves, and a set that is broken or never ends is an error, never left out.
- An old DVB stream may have no end segment: page, region, colours and object are enough there, as for FFmpeg (`part`).
- A DVD subtitle that FFmpeg gives nothing for is empty only if a decoder gives something once it is made opaque (`spu_is_clear`).
- Matroska hands on the pieces of a DVD subtitle one by one, each with a time of its own; `join_spu` puts them together before FFmpeg sees them, since its decoder keeps what it did not finish and puts it before the next one. For the same reason the decoder starts anew after damage.
- Only what an input that begins in the middle refers to (`whole`) may be missing.
- A lone subtitle file keeps its times (`start_us` is 0 there, though FFmpeg names another).
- Matroska seeks to the first keyframe of the video, behind the first subtitle, so `rewind_input` opens it again.
- `overlay` gets a picture at each start and an empty one at each end (`clear_us`, dropped when the next begins by then); it blends, never this code. With `eof_action=pass` it would drop a last subtitle without an end as soon as the input ends, so that one gets an end far away (`is_passed`, `FOREVER_US`); without it a far end would add a picture there, so never do that always.
- White on HDR is 203 cd/m2 (`to_hdr`); `test_bitmaps_hdr` has numbers worked out apart from the code.
- The `ffmpeg` program is the reference for places and pixels, but it leaves out a subtitle at 0 s in the first picture.

## FFmpeg outlet (`packages/ffmpeg/native/pion_ffmpeg_outlet.h`)

- slot kind 11, a part of `pion_ffmpeg.c`, included once at its end; its tests are in `pion_ffmpeg_outlet_test.h`.
- An outlet is held by its handle and by its writer, and its lock is a leaf.
- Calls on it only pin it, since `outlet_next` waits in there; so `outlet_close` and `writer_close` end every wait before they drain.
- The writer waits in `outlet_room` alone, behind every check that refuses a call and before it has done anything, never in `outlet_put`: what a call makes always goes in, or a thread that writes and takes in turn waits for itself.
- `writer_open_outlet` takes the outlet before it checks anything else, so that whoever waits for a piece hears of every refusal.
- Nothing in an output may go back in the file (`outlet_prepare`): there is no seek to refuse it, FFmpeg only leaves it out.
- A `Start` has to be one: `test_outlet_formats` decodes from each of them in each format, with the header in front. FFmpeg marks them, but not in MPEG-TS (`is_ts_start`), and in MP4 only `default_base_moof` lets a fragment stand without those before it.
- What a fragmented MP4 cannot say is an error or said later, never left out (`outlet_pb`): a cover is refused, and sound that only its first packet describes delays the header.

## FFmpeg closed captions (`packages/ffmpeg/native/pion_ffmpeg_captions.h`)

- a part of `pion_ffmpeg.c`, included once at its end; tests in `pion_ffmpeg_captions_test.h`, the Pion side in `src/captions.pion`.
- FFmpeg's `cc_dec` makes the text and takes all that a field carries for one, so `cap_owner` first leaves out what belongs to another channel, to a text service or to the data about the programme (XDS), and a channel's second code is turned into the first's (`0x88`: the bit and its parity).
- `cc_dec` drops a code that is the same as the last one, however long ago, so a pair that means nothing goes in where something of others was left out.
- For H.264 and HEVC the pairs come out of the packets, without decoding, so they lie in the order of storage: `held` puts them into the order shown, and lets go of what nothing can come before any more.
- A second field that is a packet of its own is said with its picture, at the time of the first (`cap_is_second`).
- Raw streams and AVI do not say when a picture is shown, so there, and for other codecs, FFmpeg decodes.
- Damage is left out and remembered (`broken`), which the caller sees as `damaged`; `InvalidData` is the answer only when there is no cue.
- What FFmpeg does not tell of a file that breaks off (Matroska, MPEG-TS) is not told here either, and `test_captions_cut` says so.
- The decoder makes one cue at most of what it gets at once, so a picture goes in piece by piece, each up to a code that changes the screen. It is never flushed: what is still on at the end, or where the clock is set back, is taken off by the code for that (`cap_wipe`), since FFmpeg guesses an end from the cue before and drops what rolled up.
- The reference is `movie=..[out+subcc]` of the `ffmpeg` program on a film with one channel.

## FFmpeg filters that go wrong (`packages/ffmpeg/native/pion_ffmpeg_faults.h`)

- a part of `pion_ffmpeg.c`, included before `configure_graph`, which every graph goes through, the transcoder's too; tests in `pion_ffmpeg_faults_test.h`.
- What goes wrong inside a filter of `ALLOWED` is kept away here: gone around where the picture comes out right, else refused in words. Never with `av_force_cpu_flags`: that is one for the whole process, and other threads have filters open.
- `extractplanes`, `histogram`, `vectorscope` and `waveform` are asked for their formats before all others (`ask_first`): an answer they give too early lacks a half, and FFmpeg from 7.0 on reads it. A filter that takes its formats from the one in front, and says `EAGAIN` after it has set some of them, belongs on that list. The last three never have a whole answer to some formats: where such a one comes straight from a `buffer` or a `format` (`sure_format`) the graph is refused. `waveform_answers` has its lists by name, since a new format may look like one of them: run `test_half_answers`, which goes through every format, with each new version.
- `gblur` in x86 assembler needs more columns than it works on at once, and more than one row. `blur_fails` says which sizes go wrong, as a comparison with its C code found them, pixel by pixel, and `check_blur` refuses those.
- `waveform` of FFmpeg before 6.1 ends the process at a grey picture above 8 bits (`check_grey_waves`).
- Sizes, and formats that FFmpeg chose, are known only once the graph is made: what rests on them is looked at in `check_made`.

## FFmpeg filter commands (`packages/ffmpeg/native/pion_ffmpeg_command.h`)

- a part of `pion_ffmpeg.c`, included once at its end; tests in `pion_ffmpeg_command_test.h`, the Pion side in `src/command.pion`.
- After a command the filter gives what one opened with that value would, and after an error it has the value it had. FFmpeg promises neither: of the options it lets be changed, some forty end the process or go past its memory. So an option goes on `COMMANDS` only after its source was read in every supported version (is memory made for the old value, is an expression that cannot be read put back, does the size change) and after random commands on an FFmpeg built with AddressSanitizer.
- What it needs beyond FFmpeg's own checks goes into `check_change`, before anything is handed over.
- Never one that names a file, or that changes the size or format of what comes out: the filters behind are not told.
- Whoever adds one adds it to the tables in both READMEs.

## FFmpeg packets (`packages/ffmpeg/native/pion_ffmpeg_packets.h`)

- slot kind 9 (`PION_FFMPEG_SLOT_INSPECT`), included at the end of `pion_ffmpeg.c`; streaming `PacketReader` and `FrameReader` with constant memory, per-stream `end_us` DTS cutoff, `AV_EF_EXPLODE` set before `avcodec_open2` (deferred on mid-file seek and MPEG-TS), and the checks for a file that breaks off that all share (`lacks_packet`, `lacks_cluster` in `pion_ffmpeg_cut.h`).

## FFmpeg remuxer (`packages/ffmpeg`)

- slot kind 4 in the same table; it never decodes.
- Inputs open through `reader_start` (so with its protocol whitelist), once when a clip is added, to check it and find its keyframe, and again when its turn comes.
- The output is a new file `<path>.<random>.part`, renamed over the path only after the trailer is written and the file closed; every failure and an early `close` remove it.
- What `file_create` made is opened with `open_fresh`, never with a bare `avio_open`, which cuts it to nothing again: Btrfs and ext4 then write the whole file to the disk while it is closed (`test_fresh_files` counts that).
- `step` looks at the slot's `closing` bit between packets, so that a `close` on another thread cancels it: nothing else may loop over packets without that.
- All times of a clip shift by one offset per stream in ticks of the output, never through microseconds packet by packet.
- Never copy pictures shown before the first keyframe of a clip, nor drop one that a kept picture refers to (`held`), and never let a clip after the first start at an H.264 / HEVC keyframe that is no IDR (`is_clean_break`): FFmpeg writes that without a word and the result decodes wrongly.
- Matroska gives no dts for the first pictures after a seek (`put_undated`): nothing may be concluded from such a packet about the ones after it.
- Whether the input's clock was set back is told by the decode times within a clip (`clip_dts`, as the input has them), but by the time shown where a clip meets the last one (`put`): its first pictures are decoded early, by seconds when they are slow. `take` asks that (`set_back`) before it leaves out a packet for lying before the clip, or a clock set back that far loses what follows without a word. By less than a second it lets pass only what a format with such clocks gives (`AVFMT_TS_DISCONT`): in a MOV file the decode times also go back from one edit to the next, and the pictures before the clip have to stay out (`test_edits`), and a keyframe later than the one `find_start` chose may come first, as the unseen end of the edit before (`AV_PKT_FLAG_DISCARD`): the clip does not start there.
- Whatever waits in memory counts towards `COPY_HELD_BYTES`.
- Subtitles never decide how long a clip is nor when it is over (`rides`), and are never held back: `find_stop` finds the end of a clip once another one is added behind it, and that of every clip when subtitles of another file lie beside them (`over_us`, by which `output_end` cuts those), from the last packets (a container's length counts subtitles that go on longer) or, where those do not tell, from one read of the whole clip, never more: a stream may be announced and have no packet. It counts exactly the packets `take` will copy, so that a clip which ends in a gap is over before the gap; keep the two in step. `take` then cuts subtitles there and writes them at once, among the pictures they belong to.
- MP4 counts a gap in the sound as part of the packet before it: durations are used only after `fix_duration`, which knows how long a packet really is (`packet_samples`: several frames in one for Opus, AMR and IMA4; from the headers for FLAC and DTS; the most one can hold for ALAC and Vorbis).
- Do not use `AVDISCARD_NONKEY`: it changes times.
- Times come from untrusted files: they go through `near_us` / `is_far` / `placed` (`FAR_US`) before anything is added to them, never through a bare `av_rescale_q`, which answers `INT64_MIN` when it overflows.
- Compare a clip with `like`, the first input's own parameters, not with the output's streams: muxers change those (AAC from ADTS).
- Streams of other files (`track_t`) are lanes with a reader of their own, behind those of the clips: `track_one` takes a packet of theirs only once the clips have shown that far, so that they end with the last clip and say nothing about how long the output is (`beside`).
- A hidden beginning is an edit list and must stay the caller's explicit choice, documented as still in the file; refuse it where it cannot be done.
- While the trailer moves the index, only the interrupt callback sees a `close`, and FFmpeg then stops without an error: check it again before the rename. The step that a `close` interrupts answers `BAD_HANDLE` as the later ones do.
- New failure codes reach Pion as `FfmpegError::Other` with a named constant, so that exhaustive matches keep compiling.

## FFmpeg copies of an address and into an outlet (`packages/ffmpeg/native/pion_ffmpeg_live.h`, `src/live.pion`)

- a part of `pion_ffmpeg.c`, included once at its end; tests in `pion_ffmpeg_net_test.c` (`test_cop*`) and `pion_ffmpeg_outlet_test.h`.
- An address is opened once and only read forward: nothing here may open it again or seek, so `live_next` finds in the packets that come where the output starts, and what a file is asked beforehand (`find_start`, `find_stop`, the chapters of a MOV) has to wait or be left out.
- `remux_stop` and `remux_close` only pin the slot, since a step may wait for the server or for room meanwhile.
- An error of the input's keeps the output (`lost`): each step says it again until `stop`, and then the steps finish the output; one of the output's own ends all as ever, and so does an outlet that was closed (`closed`, which `net_is_over` reads without its lock): nobody is left to take the rest.
- `stop` before the first packet of `primary` is `EMPTY`, whatever sound went before.
- A packet that a stop cut short is thrown away (`live_read`), and so is a description that a stop cut short, which FFmpeg may call a success (`remux_add_url`).
- `remux_open_outlet` takes the outlet first, and in Pion every refusal comes after it (`begin_copy`), so that whoever waits for a piece hears of it.

## FFmpeg bitstream filters (`packages/ffmpeg/native/pion_ffmpeg_bsf.h`)

- a part of `pion_ffmpeg.c`, included once, at its end; tests in `pion_ffmpeg_bsf_test.h`, which `pion_ffmpeg_test.c` includes.
- Filters are made one by one (`bsf_parse`), never by `av_bsf_list_parse_str`, and looked up in `BSFS` by the name of the filter FFmpeg found.
- A filter goes on that list only after its source was read in every supported version for files, connections, code, codecs by name, devices and sleeps; `test_bsf_listed` fails on one that is on neither list, and on an option of text that nobody has looked at.
- A chain belongs to one stream of the output and runs through all clips, behind `put` (so behind the cuts, the joins and the order of the times) and before `write_packet`; whatever it does to the times is checked behind it (`bsf_times`).
- The output's stream is described by what comes out, before the file is created.
- `bsf_labels` writes into the container what a `*_metadata` filter writes into the stream, and `bsf_relabel` the codec that FFmpeg's text filters forget: a new option that a container has a word for belongs there, with a line in `test_bsf_labels`, which reads each label from both.
- What a filter drops may be meant, but a stream of which nothing is left, or a packet a filter fails on, is an error: never go on without it as the `ffmpeg` command does.
- A container's own filters stay FFmpeg's (`headers_in_band` too); only where they would leave the headers out, since packets have start codes already, `bsf_for` puts `*_mp4toannexb` first.

## FFmpeg input options (`packages/ffmpeg/native/pion_ffmpeg_input.h`)

- a part of `pion_ffmpeg.c` like the one before, with tests in `pion_ffmpeg_input_test.h`.
- An option goes on `INPUT_OPTIONS` only after its source was read in every supported version: allowed when it stays with the data given, else with the reason and, where there is one, the way to do it; `test_input_listed` fails on one that is not there.
- Each is tried on an object of its own (`input_try`) before anything is opened, and what `avformat_open_input` leaves over is an error (`input_opened`).
- With `open_url` an option has one place: `input_of_network` sends what the table allows back from the network's options to the input, unless a protocol on the list has it too, and refuses what the table refuses.
- `input_t` is counted, under the lock of its holder, since a remuxer opens an input again.
- `INPUT_CUT` is the package's word for a file that is not whole. Of data without a header it is found at opening when the length is known (`input_opened`), else behind the last whole packet (`input_read`); of everything else see the next section.
- Muxers that open their own files (`AVFMT_NOFILE`) get `open_piece` and `close_piece` (`watch_pieces`, in `pion_ffmpeg_pieces.h`), and every call of FFmpeg that writes goes through `or_lost`: `hls` and `dash` drop the error of a piece, opening the last one too, and a full disk must not look like a finished film (`test_input_full`). They only log when a file written as `<name>.tmp` cannot be renamed, so one that is closed and still there afterwards counts as lost (`pieces_left`).

## FFmpeg inputs that break off (`packages/ffmpeg/native/pion_ffmpeg_cut.h`)

- a part of `pion_ffmpeg.c`, included once at its end; tests in `pion_ffmpeg_cut_test.h`, the Pion side in `src/cut.pion`.
- The reader, the copy and whatever else decodes or copies packets have to say the same of the same file: they read with `read_whole` or `next_whole`, never with `next_packet`, take AVERROR_EOF for the end, and then ask `breaks_off` whether it was one, and `cut_says` for the words.
- `next_packet` still gives half a packet, for those who look at a file (`PacketReader`, captions, keyframes).
- Ask with the end of what is wanted: a clip or track that lacks nothing is no error. A clip that has nothing to copy for that reason says so too (`remux_add`), not `COPY_EMPTY` nor that it does not fit the clip before it, unless `keep_cut` is on. Of a track beside the clips that is known only once the clips went on past it (`track_one`).
- A copy reads all streams of its inputs, so those it passes over are in `unread` (`map_streams`, `track_read`): sound alone may be whole where the pictures are not.
- To the MP4 demuxer each packet behind the end is `AVERROR_EOF`, and it has passed over it then: that is not the end yet. `read_whole` goes on, since sound may be there where pictures due earlier are not. Going to a place behind the end must succeed, as in a file and with HTTP (`mem_seek`), or the demuxer stays at that packet for ever. Some versions call it `AVERROR_INVALIDDATA` where the input cannot be gone to but is read on to the end (parts), which `eof_reached` tells from damage: that stays an error. It goes on only until each stream has given the last whole packet that the index knows of (`is_all_given`), or a film without its second half costs a seek for each packet of it. Whoever puts the demuxer elsewhere calls `forget_end`.
- `pion_ffmpeg_cut.h` is in the browser's build too, where only the packet reader says `INPUT_CUT` (the engine there has its own words for it, `CUT_SHORT`); `scripts/c-suite.sh` compiles that with `-D__EMSCRIPTEN__`.
- Without an index or a length in the file nothing is concluded, and a half packet counts only in containers that say how long each packet is: a streamed WAV or an MPEG-TS that is whole ends like that too. A film that is whole must never be called broken, since the copy would then refuse it.
- A copy of an address has no `keep_cut`, since `stop` keeps what came after any error of the input (`live_cut`); nothing may go back in it, so there Matroska is not told.
- The length that a Matroska file gives is read from its first bytes. From a feed, parts or memory they are kept as they go by (`cut_learn`): a program need not have them any more at the end, and parts cannot go back.
- An MP4 whose index lies behind what it speaks of, in an input that cannot go back (a server without ranges, a pipe, parts), opens like any other and then gives nothing: FFmpeg passes over the pictures to find the index and fails at the first packet. `learn_reach` keeps how far back its buffer still reaches once the index is known, `went_by` compares the index with that, and `read_any` answers `INDEX_LAST` to all who read (`test_index_last`). It counts the streams that the demuxer reads, not those that are wanted: a copy lets it read all and passes over the rest itself (`test_index_last_partly`). Ask it only once FFmpeg has failed, never at opening: a program may want no more than to look at the film, a small one is still whole in the buffer, and a track whose media lies in another file has an index that nobody follows. An end is no failure, since what is wanted may have come whole. Of H.263 and MPEG-4 Part 2 only a packet says how large the pictures are, so there the header of a copy fails before the first read, and so does the transcoder's choice of a stream: both ask too.

## FFmpeg marks, attachments and timecode (`packages/ffmpeg/native/pion_ffmpeg_streams.h`)

- a part of `pion_ffmpeg.c` like the two before, with tests in `pion_ffmpeg_streams_test.h`.
- `MARKS` says which dispositions come back out of a container in every supported FFmpeg; muxers drop the others without a word, so one that is asked for and not in there is refused. Those of `apart` exclude each other there. `test_marks_table` writes and reads each, and every two: a row changes only with what that test finds.
- `extras_t` is what a caller gives beyond the rest, for the writer and the remuxer alike; whoever is handed one frees it, also after an error.
- Attachments come behind all streams that have packets, whose numbers they must not move (before the cover in a copy, which `remux_stream` counts on, behind it in a writer); those of the inputs count towards the same limits as the caller's, before anything is created.
- `clock_move` moves the timecode by whole pictures of the timecode's own rate, once, for the first clip; `clock_on` in the tests counts apart from it, picture by picture, so never let one call the other.

## FFmpeg transcoder (`packages/ffmpeg/native/pion_ffmpeg_transcode.h`, `src/transcode.pion`)

- Slot kind 12, a part of `pion_ffmpeg.c`, included once at its end; tests in `pion_ffmpeg_transcode_test.h`.
- The `ffmpeg` command is the measure: the same settings give the same bytes. CI has no time to compare them, so after a change to times, to the order of filters or to how an encoder is opened run `sh packages/ffmpeg/e2e/transcode/compare.sh`, which takes its commands out of the table in `README.md`: that table is what is tested, and its Pion lines stand in `e2e/transcode/src/main.pion`.
- An encoder is opened from the first frame that leaves the filters, never from the configuration, so that nothing of the picture has to be told twice; the file is made once all are open.
- Three threads: `read_main` decodes, `filter_main` filters, `step` encodes and writes. What comes next may depend on the times in the film alone (`wanted`, `next_stream` only says what is worth decoding early), or the bytes differ from run to run.
- A graph that is not built yet comes before all others (`filter_round`): frames for its other ends would pile up without a limit.
- `t->lock` is a leaf. `quit` ends the two threads, `closed` also a write that is under way: finishing sets the first and still has to write.
- `stop` cuts a file off where the encoders are, but of an address it only ends the input (`is_stop_due`): the one reading thread may wait for the server on behalf of one stream while packets of another lie there, and nobody gives those again. A filter without an end (`endless`) would never come to it, so then it cuts there too.
- `close` leaves the freeing to a thread, since an encoder takes its time; tests wait for those with `tc_settle`.
- A decoder that refuses a packet is damage (`is_damage`), told once by `step`, and the film goes on when it is called again; everything else ends all outputs.
- A setting that this way cannot honour is `BAD_ARG`, never left out.
- A stream with the encoder `copy` is read on the reading thread and goes past the filters, but the order in which packets are written is still told by their times alone. When pictures are copied the whole clip starts at their keyframe, the streams that are encoded too.
- An address is only read forward, as in a copy of one: `find_first` waits for its first keyframe. When it gives no more, for whatever reason, `tc_read` makes that the end, so that all who are behind it finish; `step` then says why (`TC_CUT`) until `stop`, after which the outputs are finished.
- An input that breaks off is told the same way. Which streams were still wanted (`ran_out`) and whether one lacks something is asked only at the end (`look_for_cut`), never while reading: how far ahead a decoder works differs from run to run, and the answer must not. The filters may want less than a clip has, and that is no error.
- What is copied is written only as far as the encoders are (`is_copy_due`), so that `stop` ends all streams at one time, and `step` tells of no progress before there is a file to keep.
- Which subtitles go along, and in which format, is the command's own rule (`fftools`), so read it again with a new version; only into MP4 and MOV they go unasked. The streams of an output may come in any order (a graph's first), so look at the kind of each. They never decide when an output is over.
- ThreadSanitizer cannot see inside FFmpeg: `__tsan_default_suppressions` leaves out races with one side in its libraries only.
