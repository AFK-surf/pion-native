# ctests.sh <unpacked archive>: the bridge's C tests on it, side by side
set -u; L=$1; N=packages/ffmpeg/native; F="-std=c11 -O1 -Wall -Wextra -Werror -DPION_FFMPEG_TESTING -I$L/include"; LL="-L$L/lib -Wl,-rpath,$L/lib -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread -ldl"
uname -a; mkdir c; for s in ffmpeg ffmpeg_test ffmpeg_net_test ffmpeg_device_test; do cc $F -c $N/pion_$s.c -o c/$s.o || touch c/bad & done; wait; [ ! -e c/bad ] || exit 1
export TMPDIR=$PWD/c; for s in ffmpeg_test ffmpeg_net_test ffmpeg_device_test; do (cc c/ffmpeg.o c/$s.o $LL -o c/$s && timeout 140 c/$s >c/$s.log 2>&1; echo $? >c/$s.rc) & done; wait
r=0; for s in ffmpeg_test ffmpeg_net_test ffmpeg_device_test; do echo "== $s rc $(cat c/$s.rc)"; [ "$(cat c/$s.rc)" = 0 ] || r=1; grep -nE "[.][ch]:[0-9]+:|skipped|bytes when" c/$s.log | head -30; tail -4 c/$s.log; done; exit $r
