# ffmpeg_stream

[中文说明](README.zh.md) · [Every type and function](API.md)

Plays HLS (RFC 8216) and DASH (ISO/IEC 23009-1) with [`ffmpeg`](../ffmpeg): gives the pictures and the sound of a stream, goes to any time, and changes the quality on the way.

**It opens no connection.** It says which address it needs next, and the program fetches it, or refuses. Every address in a playlist or a manifest was written by somebody else, so the program alone decides where its connections go.

It plays recordings and [live streams](#live-streams). `Stream::open` takes the address of either kind, and what follows holds for both; [DASH](#dash) says what is different there. Not planned: `SAMPLE-AES`, DRM; the stream fails with `Unsupported` for these, it never plays something wrong. A low latency playlist plays as an ordinary live stream, so without the low latency.

## What to use

| To do this | Use |
| --- | --- |
| Play a recording or a live stream | `Stream::open`, `Stream::reader`, `StreamReader::read_frame` |
| Fetch what it asks for, or refuse an address | `Stream::next`, `give`, `done`; `refuse` |
| Try again, or leave a segment out, when something cannot be fetched | `Stream::fail` |
| Go to another time, or back to live | `Stream::seek` |
| See which qualities and sounds there are, and change them | `Stream::info`, `pick_quality`, `pick_sound` |
| Skip late video frames without interrupting sound | `StreamReader::set_video_skip_before`, `take_skipped_video`, `set_video_discard` |
| Save a stream as a file, or a picture of it | Give the pictures and the sound to `Writer` or `encode_image` of [`ffmpeg`](../ffmpeg) (encodes again) |
| Make HLS or DASH | Not this package: `Writer::open` of [`ffmpeg`](../ffmpeg) writes them into a local folder |

**Not there yet** (what is marked "in work" is being written):

- Sound on a loudspeaker, pictures on a screen (in work). For now this package gives decoded pictures and sound, and the program decides how to play them
- Reading the subtitles of a stream

## Use

Two sides work at the same time. Some threads serve:

```pion
fn serve(world : World, s : ffmpeg_stream::Stream) -> Unit {
  while let Some(ask) = s.next() {
    if !allowed(ask.url) {
      s.refuse(ask.id)
      continue
    }
    // `ask.range` is the part that is wanted, if not all of it. For each piece that comes:
    //   match s.give(ask.id, bytes) {
    //     More => ()
    //     Wait => if !s.room(ask.id) { break } // enough is waiting: read no more until there is room
    //     Unwanted => break                    // the reader went elsewhere: hang up
    //   }
    // Then `s.done(ask.id)`, or `s.fail(ask.id, what)` when it did not work.
    fetch(world, s, ask)
  }
}
```

One thread reads:

```pion
let s = ffmpeg_stream::Stream::open("https://example.com/film.m3u8", ffmpeg_stream::stream_options())?
scope(world, fn(sc : Scope) -> Unit {
  for _ in 0..<2 {
    spawn(sc, fn() -> Unit { serve(world, s) })
  }
  play(s) // `s.reader()`, then `read_frame` until it answers `None`
  s.close() // ends the threads, whatever happened
})
```

[`examples/play`](examples/play/src/main.pion) is all of that with a web server: `pionc run examples/play -- https://example.com/film.m3u8 10 60 out.jpg` decodes 10 seconds from the first minute on and saves a picture.

## Redirects

Look at the new address **before** connecting there, not after the answer came: by then the request has been sent. So turn off what follows redirects by itself in your HTTP library, and for each redirect:

1. check the new address by the same rules as the first,
2. look its name up once, check the IP address, and connect to that very address (a second lookup can answer something else),
3. call `moved(ask.id, url)`, since what a playlist names without a server is then looked for at the new address.

`examples/play` does it in this order; take that over when addresses come from other people.

## When something cannot be fetched

By default nothing is left out: the reader gives what comes before and then fails. `Stream::fail` says what to do:

| | |
| --- | --- |
| `Retry(ms)` | It is asked for again after that time, under a new `id`. `Ask.tries` says how often it failed. The reader waits for `timeout_ms` all the same: a promise to try again brings nothing |
| `Skip` | A segment is left out. What follows keeps its time, so there is a hole, and `Stream::skipped` says from when on and how long. For a playlist, a key or an initialization this is `Stop` |
| `Stop` | The reader fails with `Failed` |

When nothing comes for `timeout_ms` that brings the reader further it fails with `TimedOut`. What does not count: a try that fails, or that gets no further than the one before; a live playlist that says nothing new; sound that goes on while the pictures are stuck, and the other way round. So a program that wants to sit out an outage of a minute sets `timeout_ms` to more than that and answers `Retry` meanwhile. Meanwhile about three pictures, the last that came, are still in FFmpeg being put in order: they come out once more data does.

## Seeking, qualities, sizes

- `seek` works from any thread. Asks that are of no use any more are over: `give` answers `Unwanted`, `wanted` says `false`, and bytes that come late do nothing. Playlists give times that may be some milliseconds off the segments' own, so a time exactly between two segments can give the first picture of the second.
- `pick_quality` goes over with the first segment that has not come yet, without a hole or a repetition. `StreamReader::quality` says which one the last picture was from. Nothing changes by itself: the program knows how fast its connection is.
- **Pictures then have another size**, that of the new quality. Each `VideoFrame` has its own `width` and `height`. For one size all the time set both in `StreamOptions.read`; every quality is scaled to it.
- Sound keeps the rate and the channels it began with, whatever the later segments have.
- `EXT-X-DISCONTINUITY` (advertisements in between): clock, codec and size may all change there. The times that `read_frame` gives go on without a jump.

## Live streams

- `StreamInfo.is_live` says that more will follow. `next` then asks for the playlist again whenever it is due, also while the reader does nothing, so keep serving.
- It begins as far from the end as the playlist says, or else three segments. `from_us` and `duration_us` are the first and the last time that can be had now: call `info` again, both grow.
- **Times** count from the first segment of the first playlist that came, not from the start of the broadcast. They follow the clock within the segments, so they stay right for days even where the playlist rounds. What was played keeps its times. None is below 0; where the playlist gave lengths that were far off, `from_us` moves to where the first segment really begins once that was heard.
- `seek` goes anywhere in that range. An earlier time means the first there is, a later one the place where the stream would begin: `seek(9223372036854775807L)` goes back to live.
- **Who falls behind**, after a long pause perhaps, goes on with the first segment the server still has. `skipped` says from when on and how long the hole is.
- When the server says it was the last segment, `is_live` becomes `false` and the reader ends with `None`. A server that lists nothing new for `timeout_ms`, or for three times the length of a segment if that is longer, counts as gone: `TimedOut`.

## DASH

A manifest (`.mpd`) is asked for as `AskKind::Playlist`, and so is everything else that is no segment: the index of a file, and the time of day.

| Segments | |
| --- | --- |
| `SegmentTemplate` | addresses made from numbers or times, with one length for all or with a `SegmentTimeline` |
| `SegmentList` | one address after the other, or ranges of one file |
| `SegmentBase` | one file with an index (`sidx`), which is asked for first, as a range |
| nothing of these | one file that is a single segment |

- **Periods** follow each other without a jump, whatever clock, codec or size each has. Segments that begin before their period or end behind it are cut there. `StreamInfo` lists what the period with the most versions has; in the others the version that is closest is played.
- **Sound** nearly always comes in segments of its own, so let at least two threads serve. The sound that the manifest calls the main one comes first.
- **Live streams** are often manifests that are loaded only once, and the time of day says which segments there are. `ffmpeg_stream` takes that from the server where the manifest says how (`UTCTiming`: `direct`, `http-iso`, `http-xsdate`), else from the clock of the machine. If that is wrong by more than some seconds, segments are asked for too early or the stream begins too far back. When the time cannot be had from the server, the clock of the machine has to do.
- `Unsupported`: DRM where nothing else is offered, parts of the manifest that lie elsewhere (`xlink`), segments that are WebM only, an index of indexes. Pictures for fast forward and versions that a player must not take without knowing what they are (`EssentialProperty`) are left out of the menu. A low latency stream plays with whole segments, so without the low latency. Events and subtitles are not read.

## Limits

| `StreamOptions` | Default | At most | |
| --- | ---: | ---: | --- |
| `ahead` | 3 | 16 | segments asked for ahead, of pictures and of sound of its own |
| `max_asks` | 2 | 8 | asks that are out at the same time |
| `max_segment_bytes` | 64 MiB | 256 MiB | a larger one fails with `TooLarge` |
| `max_waiting_bytes` | 128 MiB | 1 GiB | given and not played yet; beyond it `give` answers `Wait` |
| `timeout_ms` | 30000 | | live at least three times the length of a segment |

Whoever goes on giving after `Wait` is not stopped until the segment is larger than `max_segment_bytes`. The segment that the reader needs next is always let in, or it would wait for ever.

## What it reads

- HLS: segments of MPEG-TS, fragmented MP4 (`EXT-X-MAP`), ADTS and MP3, whole or as byte ranges; sound in playlists of its own (`EXT-X-MEDIA`); variables (`EXT-X-DEFINE`); `EXT-X-GAP`.
- DASH: segments of fragmented MP4 and MPEG-TS, found in the ways [above](#dash).
- `AES-128`. A key is asked for like everything else (`AskKind::Key`). It is decrypted in Pion, about 40 MB a second on one core of a busy server: far more than a film needs, but not free on a phone.
- Subtitles are not read.

It uses the FFmpeg that `ffmpeg` brings along, or the system's, 5.1 or later: see [there](../ffmpeg/README.md#installing-and-licence) for choosing and shipping it. Not in the browser.

Tested with segments that FFmpeg makes, with the examples of RFC 8216 and of ISO/IEC 23009-1, with damaged ones, and by hand with public streams, recorded and live. For DASH, pictures and sound were compared for seven manifests, one for each way to list segments that FFmpeg wrote, with what the `ffmpeg` command line decodes from them: the same bytes.
