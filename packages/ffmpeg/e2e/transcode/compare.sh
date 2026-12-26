#!/bin/sh
# Runs each command of the table in README.md and the Pion lines beside it, and compares what they make: every packet,
# every time and all that the files say of their streams. Then the first two rows again with films of other kinds, and the last two with some.
#
#   sh packages/ffmpeg/e2e/transcode/compare.sh    # wants pionc, and `ffmpeg` and `ffprobe` of the FFmpeg that it links
#
# FFmpeg 7.0 or later, with libx264, libx265 and libass; no CI job has that. EXE: the program, already built.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=$(mktemp -d)
[ ! -e /tmp/subs.srt ] || { echo "/tmp/subs.srt is there already"; exit 1; } # the table names it so: `files` wants full paths
trap 'rm -rf "$dir" /tmp/subs.srt' EXIT
exe=${EXE:-$dir/exe}
[ -n "${EXE:-}" ] || "${PIONC:-pionc}" build -o "$exe" "$here"
cd "$dir"
mkdir in
q="ffmpeg -hide_banner -v error -nostdin -y"
film="-f lavfi -i testsrc2=s=640x360:r=30:d=4"
tone="-f lavfi -i sine=f=440:d=4:r=44100"

# The usual film, and those of other kinds.
$q $film $tone -c:v mpeg4 -b:v 2M -bf 2 -c:a aac -ac 2 -metadata title=Film -metadata:s:a:0 language=deu in/in.mp4
$q -f lavfi -i testsrc=s=640x360:r=30:d=2 -f lavfi -i sine=f=880:d=2:r=44100 -c:v mpeg4 -c:a aac -ac 2 in/b.mp4
$q $tone -c:a mp2 in/music.mp3 2>/dev/null || $q $tone -f mp2 in/music.mp3
printf '1\n00:00:00,500 --> 00:00:02,000\nHello there\n' >/tmp/subs.srt
$q $film $tone -c:v ffv1 -pix_fmt yuv420p10le -c:a pcm_s16le in/ten-bits.mkv &
$q $film -c:v ffv1 -pix_fmt yuv444p in/yuv444.mkv &
$q $film -c:v ffv1 -pix_fmt gray -color_range tv in/grey.mkv &
$q $film -c:v libx265 -pix_fmt yuv420p10le -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc -x265-params \
  "log-level=0:hdr10=1:master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50):max-cll=1000,400" in/hdr10.mp4 &
$q $film $tone -vf "select='not(between(n,20,35))*not(eq(mod(n,7),3))',settb=1/1000" -fps_mode vfr -c:v libx264 -c:a aac in/uneven.mkv &
{ $q $film $tone -c:v libx264 -c:a aac in/flat.mp4 && $q -display_rotation 90 -i in/flat.mp4 -c copy in/portrait.mp4; } &
$q -f lavfi -i testsrc2=s=720x576:r=50:d=4 $tone -vf interlace,setsar=16/15 -c:v mpeg2video -flags +ildct+ilme -b:v 6M -c:a mp2 in/interlaced.ts &
$q $film -f lavfi -i "aevalsrc='sin(440*2*PI*t)|sin(550*2*PI*t)|0.2*sin(660*2*PI*t)|0.1*sin(60*2*PI*t)|0.3*sin(880*2*PI*t)|0.3*sin(990*2*PI*t)':c=5.1:d=4:s=48000" \
  -c:v mpeg4 -c:a ac3 in/surround.mkv &
wait

bad=0
# compare NAME: the files in NAME/c and NAME/p
compare() {
  for f in "$1"/c/*; do
    [ -f "$f" ] && [ ! -L "$f" ] || continue
    n=${f##*/}
    case $n in *.log | *.mbtree) continue ;; esac
    word=same
    if [ ! -f "$1/p/$n" ]; then
      word="IS NOT THERE"
    elif ! cmp -s "$f" "$1/p/$n"; then
      for s in c p; do
        ffmpeg -v error -i "$1/$s/$n" -map 0 -c copy -f framecrc - >"$1/$s.crc" 2>&1
        ffprobe -v error -show_streams -show_format -show_chapters "$1/$s/$n" | grep -Ev '^(filename|size|bit_rate)=' >"$1/$s.says"
      done
      word="same streams"
      cmp -s "$1/c.says" "$1/p.says" || word="SAYS SOMETHING ELSE"
      cmp -s "$1/c.crc" "$1/p.crc" || word="OTHER PACKETS"
    fi
    echo "$1 $n: $word"
    case $word in [A-Z]*) bad=1 ;; esac
  done
}
# both NAME ROW FILE: the film goes in as in.mp4, in.mov and a.mp4
both() {
  mkdir -p "$1/c" "$1/p"
  for s in c p; do
    ln -s "$dir/in/b.mp4" "$dir/in/music.mp3" "$1/$s/"
    for n in in.mp4 in.mov a.mp4; do ln -s "$dir/in/$3" "$1/$s/$n"; done
  done
  # The commands of the row, each between backquotes in its second cell.
  sed -n 's/^|[^|]*| \(`ffmpeg [^|]*\) | `.*/\1/p' "$here/../../README.md" | sed -n "$2p" | tr '`' '\n' | grep '^ffmpeg' >"$1/commands"
  sed 's/^ffmpeg/& -v error -nostdin -y/' "$1/commands" >"$1/run"
  (cd "$1/c" && sh -e ../run >../c.log 2>&1) || { echo "$1: the command FAILED: $(head -3 "$1/c.log")"; return; }
  (cd "$1/p" && "$exe" "$2" >../p.log 2>&1) || { echo "$1: the Pion lines FAILED: $(head -3 "$1/p.log")"; return; }
}
for row in 1 2 3 4 5 6 7 8 9 10 11 12; do both "row-$row" $row in.mp4; done
for kind in ten-bits.mkv yuv444.mkv grey.mkv hdr10.mp4 uneven.mkv portrait.mp4 interlaced.ts surround.mkv; do
  for row in 1 2; do both "${kind%.*}-$row" $row $kind; done
done
for kind in portrait.mp4 interlaced.ts surround.mkv; do
  for row in 11 12; do both "${kind%.*}-$row" $row $kind; done
done
for d in row-* *-1 *-2 *-11 *-12; do [ -d "$d/p" ] && [ ! -e "$d/seen" ] && : >"$d/seen" && compare "$d"; done
rows=$(ls -d row-* | wc -l)
[ "$rows" = 12 ] || bad=1
# What is shown is what was run.
grep -o '`[^`]*`' "$here/../../README.md" | tr -d '`' | grep -E '^(ffmpeg::(transcode|measure|Transcoder)|let (clips|graph|video|big|small|same|kept) )' | while read -r line; do
  grep -qF -- "$line" "$here/src/main.pion" || echo "not in main.pion: $line"
done >missing
cat missing
[ ! -s missing ] || bad=1
[ $bad = 0 ] && echo "the same: all twelve rows, and eight other kinds of films"
exit $bad
