# builds.sh TAG text|gpl: from an empty directory, with `pionc` in the PATH, what the Chinese guide of ffmpeg at TAG says about
# this build: its row of the table of commands without the build (the error has to say what to write), then with it.
set -eu
TAG=$1 F=$2 H=$(cd "$(dirname "$0")" && pwd) O=$PWD/b-$2; mkdir "$O"; cd "$O"; T0=$(date +%s)
say() { echo "== [$(($(date +%s) - T0)) s] $*"; }
WIN=""; case "$(uname -s)" in MSYS*|MINGW*) WIN=1 ;; esac
PY=$(command -v python3 || command -v python)
curl -sfSL --retry 5 -o guide.md "https://raw.githubusercontent.com/AFK-surf/pion-native/$TAG/packages/ffmpeg/README.zh.md"
"$PY" -I "$H/blocks.py" guide.md b; B=$O/b
pionc --version | head -1; say "$(tail -1 "$B/sh0")"; . "$B/sh0" # leaves us in app
cat "$B/toml0" >>pion.toml
curl -sfSL --retry 5 -o in.mp4 https://samplelib.com/lib/preview/mp4/sample-5s.mp4
printf '1\n00:00:00,500 --> 00:00:04,000\nThe guide, word for word: 你好\n' >subs.srt
if [ -n "$WIN" ]; then SRT=$(cygpath -m "$PWD/subs.srt"); elif [ "$(uname -s)" = Linux ]; then SRT=/tmp/subs.srt; cp subs.srt "$SRT"; else SRT=$PWD/subs.srt; fi
"$PY" -I "$H/rows.py" "$O/guide.md" "$B" "$F" "$SRT"; cp "$B/row.pion" src/main.pion; sed -n '3,6p' src/main.pion
bad=0
run() { c=0; pionc run . >"$O/log" 2>&1 || c=$?; tail -12 "$O/log"; echo "rc $c"; }
say "without the build"; rm -f out.mp4; run; [ $c != 0 ] || { echo "WRONG: it works without"; bad=1; }
grep -q "prebuilt = \"$F\"" "$O/log" || { echo "WRONG: the error does not name the build"; bad=1; }
say "with the lines of the guide"; cat "$B/choose.toml" >>pion.toml; cat pion.toml; run
if [ $c != 0 ]; then
  bad=1; echo "WRONG: the row as it stands, with a path of this system, does not work"
  say "with filter_path, as the chapter on filters has it"
  sed "s|\"subtitles=[^\"]*\"|\"subtitles=\\\\{ffmpeg::filter_path(\\\"$SRT\\\")}\"|" "$B/row.pion" >src/main.pion; sed -n '3,6p' src/main.pion; run
fi
[ $c = 0 ] || exit 1
ls -l in.mp4 out.mp4; echo "x264 names itself in it: $(grep -a -c 'x264 - core' out.mp4 || true)"
cp src/main.pion "$O/kept.pion"; cp "$H/look.pion" src/main.pion; say "what came out"; run; [ $c = 0 ]; echo "LOOK $(base64 <look.jpg | tr -d '\n\r')"
cp "$O/kept.pion" src/main.pion
say "anew, with nothing in the cache"; [ -z "$WIN" ] || while x=$(type -P xz); do mv "$x" "$x.off"; hash -r; done; echo "xz: $(command -v xz || echo none)"
C2=$O/c2; [ -z "$WIN" ] || C2=$(cygpath -m "$C2"); mkdir "$O/ship"
PION_CACHE_DIR=$C2 pionc build -o ../ship/app . >"$O/log" 2>&1 || { tail -20 "$O/log"; exit 1; }
cd "$O/ship"; find . -type f -exec ls -l {} + | awk '{ print $5, $NF }' | sort -rn | head -16; du -sk . | cut -f1
APP=./app; OWN=/usr/bin:/bin; if [ -n "$WIN" ]; then APP=./app.exe OWN=/c/Windows/System32; fi
cp ../app/in.mp4 ../app/subs.srt .; say "the program, with the system alone in the PATH"; c=0; (PATH=$OWN; "$APP") || c=$?; echo "rc $c"; [ $c = 0 ] && [ -s out.mp4 ]
say end; [ $bad = 0 ] && echo "WALKED $F $TAG" || { echo "WALKED $F $TAG, but see WRONG above"; exit 1; }
