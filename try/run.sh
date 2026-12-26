# run.sh TARGET FLAVOUR PREBUILT PIONC: the C tests over the pinned archive, then a program that names it in its pion.toml
set -u; T=$1 F=$2 P=$3 PIONC=$4 R=$PWD; N=$R/packages/ffmpeg/native; date -u +%T
case $T in windows*) X=.exe; L="-lpthread"; FONT=C:/Windows/Fonts/msyh.ttc; NAME="Microsoft YaHei" ;; *) X=; L="-lm -lpthread -ldl"; FONT=/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc; NAME="Noto Sans CJK SC" ;; esac
mkdir -p o/fonts; ls -l "$FONT" && cp "$FONT" o/fonts/; FONT=$R/o/fonts/$(basename "$FONT"); [ -z "$X" ] || FONT=$(cygpath -m "$FONT"); sh packages/ffmpeg/bundled/fetch.sh $T $F ff || exit 1; B=$R/ff/lib; ls ff/lib ff/licenses | tr '\n' ' '; echo
C="gcc -std=c11 -Wall -Wextra -Werror -Iff/include"; O=$(mktemp -d); LL="-Lff/lib $([ -n "$X" ] || echo -Wl,-rpath,$B) -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil $L $([ -z "$X" ] || echo -lws2_32)"
$C -O2 -DPION_FFMPEG_TESTING -c $N/pion_ffmpeg.c -o $O/b.o & $C -O0 -DPION_FFMPEG_TESTING -c $N/pion_ffmpeg_test.c -o $O/t.o & [ -n "$X" ] || $C -O0 -DPION_FFMPEG_TESTING -c $N/pion_ffmpeg_net_test.c -o $O/n.o & [ -n "$X" ] || $C -O0 $N/pion_ffmpeg.c $N/pion_ffmpeg_version_test.c $LL -o $B/pion_ffmpeg_version & wait
gcc $O/b.o $O/t.o $LL -o $B/pion_ffmpeg$X || echo "NOT COMPILED"; [ -n "$X" ] || gcc $O/b.o $O/n.o $LL -o $B/pion_ffmpeg_net || echo "NOT COMPILED net"
date -u +%T
case $F in *-text | *-gpl) export PION_FFMPEG_TEST_FONT="$FONT" PION_FFMPEG_TEST_FONT_NAME="$NAME" ;; esac; mkdir -p o/shared # a build that draws no text fails the test when a font is named
r() { n=$1; shift; mkdir -p "$R/o/$n"; s=$(date +%s); (cd "$R/o/$n" && TMPDIR=$R/o/$n "$@") >"$R/o/$n.log" 2>&1; c=$?; echo "== $F $n: rc $c in $(( $(date +%s) - s )) s"; [ $c = 0 ] || { grep -v "^ok \|^skipped" "$R/o/$n.log" | head -5; tail -5 "$R/o/$n.log"; echo $n >>"$R/o/failed"; }; }
S=$R/o/shared; [ -z "$X" ] || S=$(cygpath -m "$S")
[ -z "$X" ] || r alone $B/pion_ffmpeg$X & for i in 1 2 3; do r $i $B/pion_ffmpeg$X "$S" & done; [ -n "$X" ] || r net $B/pion_ffmpeg_net & [ -n "$X" ] || r versions $B/pion_ffmpeg_version &
wait; cat o/1.log o/2.log o/3.log | grep -i skip | sort | uniq -c; grep -h "Chinese" o/?.log | head -5; date -u +%T
sed "s/FLAVOUR/$P/" try/app/pion.toml >o/pion.toml; [ "$P" != default ] || sed -i '/link.dep/,$d' o/pion.toml; cp o/pion.toml try/app/pion.toml; tail -3 try/app/pion.toml
export FONTS=$(dirname "$FONT") FONT_NAME="$NAME" PION_CACHE_DIR=$R/o/cache; mkdir -p o/app
"$PIONC" build --release try/app -o o/app/app$X || echo app >>o/failed; ls -l o/app o/app/lib 2>/dev/null | head -30; (cd o/app && WORK=$(cygpath -m "$PWD" 2>/dev/null || pwd) ./app$X) | tee o/app.log; date -u +%T
case $P in text | gpl) grep -q '^DRAWN: [0-9][0-9][0-9]' o/app.log ;; *) grep -q '^REFUSED.*prebuilt = "text"' o/app.log ;; esac || { echo "the program"; echo app >>o/failed; }
case $P in gpl) grep -q ', GPL version 2 or later, libx264 true, libx265 true' o/app.log ;; *) grep -q ', LGPL version 2.1 or later, libx264 false, libx265 false' o/app.log ;; esac || { echo "the licence"; echo licence >>o/failed; }
[ ! -e o/failed ] || { echo "FAILED: $(cat o/failed | tr '\n' ' ')"; exit 1; }; echo "ALL OK $T $F"
