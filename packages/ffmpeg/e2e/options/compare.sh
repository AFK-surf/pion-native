#!/bin/sh
# Runs each command that stands above an arm of src/main.pion, and that arm, and compares what they make: every packet, every time and all
# that the files say of their streams.
#
#   sh packages/ffmpeg/e2e/options/compare.sh [OPTION...]    # wants pionc, and `ffmpeg` and `ffprobe` of the FFmpeg that it links
#
# FFmpeg 7.0 or later, with libx264, libx265, libmp3lame and libass; no CI job has that. EXE: the program, already built.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dir=${DIR:-$(mktemp -d)}
[ -n "${DIR:-}" ] || trap 'rm -rf "$dir"' EXIT
exe=${EXE:-$dir/exe}
[ -n "${EXE:-}" ] || "${PIONC:-pionc}" build -o "$exe" "$here"
cd "$dir"
mkdir in
q="ffmpeg -hide_banner -v error -nostdin -y"
film="-f lavfi -i testsrc2=s=640x360:r=30:d=4"
tone="-f lavfi -i sine=f=440:d=4:r=44100"
$q $film $tone -c:v mpeg4 -b:v 2M -bf 2 -c:a aac -ac 2 -metadata title=Film -metadata:s:a:0 language=deu in/in.mp4
$q -i in/in.mp4 -c:v libx264 -c:a copy in/x264.mp4 &
$q -f lavfi -i testsrc=s=640x360:r=30:d=2 -f lavfi -i sine=f=880:d=2:r=44100 -c:v mpeg4 -c:a aac -ac 2 -metadata title=B -metadata artist=Me in/b.mp4 &
$q $tone -c:a libmp3lame in/music.mp3 &
$q -f lavfi -i sine=f=660:d=9:r=44100 -c:a libmp3lame in/long.mp3 &
$q -f lavfi -i sine=f=660:d=2:r=44100 -f lavfi -i testsrc2=s=320x180:r=30:d=4 -map 1:v -map 0:a -c:v mpeg4 -c:a aac in/short.mp4 &
$q -f lavfi -i sine=f=330:d=2:r=48000 -c:a pcm_s16le in/in.wav &
$q -f lavfi -i testsrc2=s=640x360:r=25:d=1 -pix_fmt yuv420p -f rawvideo in/in.yuv &
$q $film $tone -vf "select='not(between(n,20,35))*not(eq(mod(n,7),3))',settb=1/1000" -fps_mode vfr -c:v libx264 -c:a aac in/uneven.mkv &
$q $film -f lavfi -i "aevalsrc='sin(440*2*PI*t)|sin(550*2*PI*t)|0.2*sin(660*2*PI*t)|0.1*sin(60*2*PI*t)|0.3*sin(880*2*PI*t)|0.3*sin(990*2*PI*t)':c=5.1:d=4:s=48000" \
  -c:v mpeg4 -c:a ac3 in/surround.mkv &
$q $tone -af "aselect='not(between(t,1,1.5))'" -c:a aac in/gap.mkv &
printf '1\n00:00:00,500 --> 00:00:02,000\nHello there\n\n2\n00:00:02,500 --> 00:00:03,000\nAgain\n' >in/subs.srt
$q $film $tone -c:v mpeg2video -b:v 3M -c:a mp2 -ac 2 -program title=One:program_num=7:st=0:st=1 -output_ts_offset 10 in/clock.ts &
$q -f lavfi -i testsrc2=s=320x180:r=30:d=1 -pix_fmt yuv420p10le -c:v libx265 -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc \
  -x265-params "log-level=error:hdr10=1:master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50):max-cll=1000,400" in/hdr.mkv &
$q $film -c:v libx264 -timecode 01:00:00:00 in/data.mov &
printf 'not really a font' >in/font.ttf
printf hflip >in/graph.txt
printf ';FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=1500\ntitle=One\n[CHAPTER]\nTIMEBASE=1/1000\nSTART=1500\nEND=4000\ntitle=Two\n' >in/parts.txt
wait
$q -i in/in.mp4 -i in/parts.txt -map_metadata 1 -map_chapters 1 -c copy in/parts.mkv
$q -display_rotation 90 -i in/in.mp4 -c copy in/turned.mp4
cp in/x264.mp4 in/broken.mp4 && dd if=/dev/zero of=in/broken.mp4 bs=1000 seek=100 count=30 conv=notrunc 2>dd.log
$q -i in/in.mp4 -f lavfi -i sine=f=990:d=4:r=44100 -i in/subs.srt -map 0 -map 1 -map 2 -c:v copy -c:a aac -c:s srt -attach in/font.ttf -metadata:s:t:0 mimetype=font/ttf in/two.mkv
bad=0 n=0
# one NAME: the arm NAME and the command above it
one() {
  mkdir -p "run/$1/c" "run/$1/p"
  for s in c p; do ln "$dir"/in/* "run/$1/$s/"; done
  grep -B1 -F "    \"$1\" =>" "$here/src/main.pion" | sed -n 's/^    \/\/ -[^:]*: //p' | sed -E 's/(^|&& |; )(ffmpeg|ffprobe) /\1\2 -hide_banner -v error /g; s/(^|&& |; )ffmpeg /\1ffmpeg -nostdin -y /g' >"run/$1/run"
  [ -s "run/$1/run" ] || { echo "$1: NO COMMAND above it" >"run/$1/failed"; return; }
  (cd "run/$1/c" && sh -e ../run >said.txt 2>../c.log) || echo "$1: THE COMMAND FAILED: $(head -3 "run/$1/c.log")" >"run/$1/failed"
  (cd "run/$1/p" && "$exe" "$1" >said.txt 2>../p.log) || echo "$1: THE PION LINES FAILED: $(head -3 "run/$1/p.log")" >>"run/$1/failed"
}
# look NAME: tells what failed, and compares what both made
look() {
  if [ -s "run/$1/failed" ]; then cat "run/$1/failed"; fi
  made=0
  for f in $( (ls "run/$1/c"; ls "run/$1/p") | sort -u); do
    case $f in two*.log | *.mbtree) continue ;; esac # the statistics of a first pass
    [ ! -e "in/$f" ] || continue
    word=same
    if [ ! -f "run/$1/p/$f" ]; then word="IS NOT THERE"
    elif [ ! -f "run/$1/c/$f" ]; then word="THE COMMAND MAKES NONE"
    elif ! cmp -s "run/$1/c/$f" "run/$1/p/$f"; then
      word=OTHER
      case $f in *.txt | *.ttf | *.vtt) ;; *)
        for s in c p; do
          ffmpeg -v error -i "run/$1/$s/$f" -map 0 -c copy -f framecrc - >"run/$1/$s.crc" 2>&1 || :
          ffprobe -v error -show_streams -show_format -show_chapters "run/$1/$s/$f" 2>&1 | grep -Ev '^(filename|size|bit_rate|TAG:(MAJOR_BRAND|MINOR_VERSION|COMPATIBLE_BRANDS))=' >"run/$1/$s.says"
        done
        word="same streams"
        cmp -s "run/$1/c.says" "run/$1/p.says" || word="SAYS SOMETHING ELSE"
        cmp -s "run/$1/c.crc" "run/$1/p.crc" || word="OTHER PACKETS" ;;
      esac
    fi
    [ "$f" = said.txt ] && [ ! -s "run/$1/c/$f" ] && [ "$word" = same ] && continue
    made=1
    echo "$1 $f: $word"
    [ "$word" != OTHER ] || diff "run/$1/c/$f" "run/$1/p/$f" | sed -n '/^[<>]/s/^/    /p' | head -${LINES_SHOWN:-8}
    case $word in [SO]*" "*) (diff "run/$1/c.says" "run/$1/p.says"; diff "run/$1/c.crc" "run/$1/p.crc") 2>&1 | sed -n '/^[<>]/s/^/    /p' | head -${LINES_SHOWN:-8} ;; esac
  done
  [ $made = 1 ] || echo "$1: NOTHING to compare"
}
[ $# -gt 0 ] || set -- $(sed -n 's/^    "\(-[^"]*\)" =>.*/\1/p' "$here/src/main.pion")
i=0; for o; do one "$o" & i=$((i + 1)); [ $((i % ${JOBS:-4})) != 0 ] || wait; done; wait
for o; do look "$o"; done | tee seen
echo "$# options, $(grep -c '^-.*: same' seen) files the same"; ! grep -Eq '^-.*: [A-Z]' seen
