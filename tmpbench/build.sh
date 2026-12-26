# build.sh FFMPEG OUT: the bridge as the pull request has it, -O2, with that build of FFmpeg, and `swap.c` around it
set -eu
F=$1 O=$2 H=$(cd "$(dirname "$0")" && pwd); D=$(mktemp -d)
cp "$H"/../packages/ffmpeg/native/pion_ffmpeg*.[ch] "$H/swap.c" "$D"/
change() { # FILE BEFORE AFTER: the one line there
    [ "$(grep -cF -- "$2" "$D/$1")" = 1 ] || { echo "$1 has not exactly one: $2"; exit 1; }
    python3 -I -c 'import sys; p, a, b = sys.argv[1:]; s = open(p).read(); open(p, "w").write(s.replace(a, b))' "$D/$1" "$2" "$3"
}
change pion_ffmpeg_rgba.h 'crew_share(c->crew, c->threads, rgba_plan, rgba_piece, &j);' 'crew_share(c->crew, g_one ? 1 : c->threads, rgba_plan, rgba_piece, &j);'
change pion_ffmpeg.c 'rgba_threads((int)w, (int)h, tone, r->threads, av_cpu_count());' 'rgba_threads((int)w, (int)h, tone, r->threads, g_cores != 0 ? g_cores : av_cpu_count());'
change pion_ffmpeg_crew.h 'threads = crew_part(c, FFMIN(threads, CREW_MOST));' 'threads = crew_part(c, FFMIN(threads, CREW_MOST)); __atomic_fetch_add(&g_by[threads], 1, __ATOMIC_RELAXED);'
cd "$D"
cc -std=c11 -O2 -w -I. "-I$F/include" swap.c -o "$O" "-L$F/lib" -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread -ldl
rm -rf "$D"
