# ffmpeg_stream

Plays HLS (RFC 8216) with [`ffmpeg`](../ffmpeg): gives the pictures and the sound of a stream, goes to any time, and changes the quality on the way.

**It opens no connection.** It says which address it needs next, and the program fetches it, or refuses. Every address in a playlist was written by somebody else, so the program alone decides where its connections go.

It plays recordings and [live streams](#live-streams). Not there yet: DASH. Not planned: `SAMPLE-AES`, DRM; the stream fails with `Unsupported` for these, it never plays something wrong. A low latency playlist plays as an ordinary live stream, so without the low latency.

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

When nothing comes for `timeout_ms` that brings the reader further it fails with `TimedOut`. What does not count: a try that fails, or that gets no further than the one before; a live playlist that says nothing new; sound that goes on while the pictures are stuck, and the other way round. So a program that wants to sit out an outage of a minute sets `timeout_ms` to more than that and answers `Retry` meanwhile. FFmpeg then keeps the last pictures it was still sorting, about three.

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

- Segments of MPEG-TS, fragmented MP4 (`EXT-X-MAP`), ADTS and MP3, whole or as byte ranges; sound in playlists of its own (`EXT-X-MEDIA`); variables (`EXT-X-DEFINE`); `EXT-X-GAP`.
- `AES-128`. A key is asked for like everything else (`AskKind::Key`). It is decrypted in Pion, about 40 MB a second on one core of a busy server: far more than a film needs, but not free on a phone.
- Subtitles in playlists of their own are not read.

It needs FFmpeg 5.1 or later as `ffmpeg` does: see [there](../ffmpeg/README.md#linking-and-licence) for installing and shipping it. Not in the browser.

Tested with segments that FFmpeg makes, with the examples of RFC 8216 and damaged ones, and by hand with public test streams of Apple and Mux.
