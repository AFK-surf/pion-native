# win-walk.sh PACKAGE TAG HOW: the first chapter of its Chinese guide at TAG, word for word, in MSYS2's UCRT64 shell and an empty directory.
# HOW: "install" builds Pion as the guide says ("install:BRANCH" from that branch of it); else the commit of a published build.
# PACKAGE "text" and "gpl": the guide of ffmpeg on these builds (builds.sh).
set -eu
P=$1 TAG=$2 HOW=$3 H=$(cd "$(dirname "$0")" && pwd) O=$PWD/w-$1; mkdir "$O"; cd "$O"; T0=$(date +%s)
say() { echo "== [$(($(date +%s) - T0)) s] $*"; }
quiet() { "$@" >"$O/log" 2>&1 || { c=$?; tail -40 "$O/log"; exit $c; }; }
needs() { objdump -p "$1" | tr -d '\r' | sed -n 's/^.*DLL Name: //p' | sort | tr '\n' ' '; }
echo "$(powershell.exe -NoProfile -Command '(Get-CimInstance Win32_OperatingSystem).Caption' | tr -d '\r'), $MSYSTEM; xz: $(type -ap xz | sort -u | tr '\n' ' '); $(/c/Windows/System32/tar.exe --version)"
echo "FFmpeg here: $(command -v ffmpeg || echo no program), $(ls /ucrt64/include/libavcodec/avcodec.h 2>/dev/null || echo no headers)"
say "pacman -S git python mingw-w64-ucrt-x86_64-gcc"; quiet pacman -Sy --needed --noconfirm git python mingw-w64-ucrt-x86_64-gcc; gcc --version | head -1
Q=$P; case $P in text|gpl) Q=ffmpeg ;; esac
curl -sfSL --retry 5 -o guide.md "https://raw.githubusercontent.com/AFK-surf/pion-native/$TAG/packages/$Q/README.zh.md"; python -I "$H/blocks.py" guide.md b; B=$O/b n=0
[ $P != whisper ] || n=1
I=$B/sh0 # the lines that install Pion stand in the guide of whisper
[ $P = whisper ] || { curl -sfSL --retry 5 -o wguide.md https://raw.githubusercontent.com/AFK-surf/pion-native/whisper-v0.2.3/packages/whisper/README.zh.md; python -I "$H/blocks.py" wguide.md wb; I=$O/wb/sh0; }
case $HOW in install:*) sed -i "s|git clone --depth 1|& --branch ${HOW#install:}|" "$I"; HOW=install ;; esac
if [ "$HOW" = install ]; then say "git clone, install.sh"; cat "$I"; c=0; bash -e "$I" >"$O/log" 2>&1 || c=$?; tail -25 "$O/log"; git -C pion log -1 --format="Pion %H %cI"; echo "rc $c"; ls -l "$HOME/.pion/bin" "$HOME/.pion" || true; [ $c = 0 ] || exit $c; export PATH="$HOME/.pion/bin:$PATH"
else say "a published build of Pion"; curl -sfSL --retry 5 -o p.zip "https://github.com/AFK-surf/pion/releases/download/ci-toolchains-$(echo "$HOW" | cut -c1)/pion-$HOW-windows-x86_64.zip"
  sha256sum p.zip; /c/Windows/System32/tar.exe -xf p.zip; mv pion-0* pion; export PATH="$O/pion/bin:$PATH"; fi
pionc --version | head -1
case $P in text|gpl) exec bash "$H/builds.sh" "$TAG" "$P" ;; esac
say "$(tail -1 "$B/sh$n")"; . "$B/sh$n" # leaves us in app
cat "$B/toml0" >>pion.toml; cp "$B/pion0" src/main.pion; cat pion.toml
if [ $P = whisper ]; then . "$B/sh2"; say "$(cat "$B/sh3")"; . "$B/sh3" | tee said.txt; grep -q "what you can do for your country" said.txt; [ "$(tr -d '\r' <said.txt)" = "$(cat "$B/text0")" ] && echo "word for word as the guide says" || cat "$B/text0"
else curl -sfSL --retry 5 -o in.mov https://samplelib.com/lib/preview/mp4/sample-10s.mp4; say "$(cat "$B/run")"; . "$B/run"; ls -l in.mov out.mp4; cp out.mp4 "$O/../out.mp4"; fi
say "done; now anew with nothing in the cache and no xz anywhere"
while x=$(type -P xz); do mv "$x" "$x.off"; hash -r; done; ! type -a xz 2>/dev/null; echo "xz: $(type -P xz || echo none)"
PION_CACHE_DIR=$(cygpath -m "$O/c2") quiet pionc build -o ../ship/app .; cd ../ship; find . -type f -exec ls -l {} + | awk '{ print $5, $NF }' | sort -rn | head -12; echo "needs: $(needs app.exe)"
one() { if [ $P = whisper ]; then ./app.exe tiny-q5_1 ../app/jfk.wav; else ./app.exe ../app/in.mov x.mp4 && [ -s x.mp4 ]; fi; }
say "the program, with Windows alone in the PATH"; c=0; (PATH=/c/Windows/System32; one) || c=$?; echo "rc $c"
if [ $c != 0 ]; then cp /ucrt64/bin/libwinpthread-1.dll .; c=0; (PATH=/c/Windows/System32; one) || c=$?; echo "rc $c with libwinpthread-1.dll beside it"; fi
say "end"; [ $c = 0 ] && echo "WALKED $P $TAG"
