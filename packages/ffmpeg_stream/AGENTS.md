# Working on `packages/ffmpeg_stream` (for agents)

These rules come on top of those in the `AGENTS.md` at the root of the repository. What it reads with has its rules in `packages/ffmpeg/AGENTS.md`; the first of them, about `API.md` and the READMEs, holds here too.

## FFmpeg streams (`packages/ffmpeg_stream`)

- HLS and DASH over `Parts`, all in Pion, and like `ffmpeg` no workspace member.
- It opens no connection and must never do so; `examples/play` checks each address, those of redirects too, before it connects, and connects to the IP address it has checked.
- Everything shared is in `State` behind one `Mutex`, which nobody holds while parsing, decrypting or decoding (`take_work`, `Work::open`, `finish_work`); calls on `Parts` are allowed under it, since their lock is a leaf and they never wait; whoever changes what another thread may wait for rings the bell afterwards.
- An `id` is never used again, so what comes late for an old one finds nothing and does nothing.
- A lane (pictures, or sound of its own) is a row of runs; a run is what one FFmpeg reader can read: one stretch, quality and initialization.
- All runs of a stretch share one clock (`clocks`), so that sound and pictures stay together whatever the lengths in the playlist add up to; only a new stretch goes by the playlist.
- A live playlist is loaded again (`reloaded`) by the times of RFC 8216, section 6.3.4, and put on the times it had by the numbers of its segments; other playlists of the stream go beside it by dates or numbers (`beside`). Its times then follow the clock within the segments (`hear_clock`), since rounded lengths add up to minutes in a stream of days: what the clock said stays (`is_sure`), and only what lies between or beyond gives way (`timed`), so that nothing slides below time 0 (`from_zero`).
- Each lane has its own sign of life (`heard_ms`, `helps`), and nothing may be one that can come for ever while the lane stands still: no reload that says nothing new, no `Retry`, no bytes that an earlier try had too, nothing of the other lane beyond what this one waits its turn for.
- A thread that waits for room lets go of its segment once a playlist is overdue (`overdue_ms`), or nobody may be left to load it.
- A segment that the server has no more is told of (`leave_out`), never passed over without a word.
- The segment that the reader needs next must always be let in, however full it is, or both sides wait for ever.
- Playlists are untrusted: times add up to at most `MOST_US`, and what is not supported is an error, never played as something else.
- DASH (`film.pion`) becomes the same lanes and runs, with three differences: the lists of segments are made on demand for the way that is chosen (`Dash::segments`), and what they need beforehand, an index or the time of day, is an ask too; every segment has `Bounds`, since a period says itself where its clock lies, so its runs need no `clocks`, and frames outside the period are dropped in the reader (`is_within`); and a live list grows by the clock (`unix_us`) without being loaded.
- When a manifest is loaded again its segments keep their numbers by their times (`renumbered`): the server's numbers start anew in each period.
- Numbers and lengths in a manifest are untrusted and can say `r="-1"` or billions of segments: lists are counted, never written out beyond `MOST_SEGMENTS`.
