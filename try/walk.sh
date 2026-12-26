# walk.sh <repository> <blocks> <film> <out dir>: what the Chinese README says, from nothing. The version is not released yet,
# so git takes the package from a copy of the repository in which its tag exists; the commands are those of the README.
set -eu
REPO=$1 B=$2 FILM=$3 O=$4 T0=$(date +%s)
say() { echo "== [$(($(date +%s) - T0)) s] $*"; }
mkdir -p "$O"
git clone -q --bare "$REPO" "$O/reg.git"
(cd "$O/reg.git"; git update-ref refs/heads/main "$(git rev-parse HEAD)"; git symbolic-ref HEAD refs/heads/main; git tag -f ffmpeg-v0.26.0 HEAD >/dev/null)
U="$O/reg.git"; case $(uname -s) in MINGW*|MSYS*) U="/$(cygpath -m "$U")" ;; esac
git config --global "url.file://$U.insteadOf" https://github.com/AFK-surf/pion-native.git
echo "FFmpeg here: $(command -v ffmpeg || echo none); $(find /usr/include /opt/homebrew/include /usr/local/include /c/msys64/ucrt64/include /c/msys64/mingw64/include -name avcodec.h 2>/dev/null | head -1 | grep . || echo no headers)"
mkdir "$O/w"; cd "$O/w"
say "init, add"; . "$B/sh0" # leaves us in app
cat "$B/toml0" >>pion.toml; cp "$B/pion0" src/main.pion; cp "$FILM" in.mov; cat pion.toml
say "run"; . "$B/run"
say "done"; ls -l in.mov out.mp4; cp out.mp4 ../../out.mp4
say "again, with nothing to load"; rm out.mp4; . "$B/run"
say "build"; pionc build -o ../../ship/app .
(cd ../../ship; find . -type f -exec ls -l {} + | awk '{ print $5, $NF }')
# what is missing in ours
sed 's|ffmpeg::transcode(args\[1\], args\[2\])|ffmpeg::transcode(args[1], args[2], video=Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "libx264" }))|' "$B/pion0" >src/main.pion
say "libx264"; pionc run . -- in.mov x.mp4 && exit 1 || true
sed 's|ffmpeg::transcode(args\[1\], args\[2\])|ffmpeg::Reader::open_url(args[1], ffmpeg::read_options())|' "$B/pion0" >src/main.pion
say "https"; pionc run . -- https://github.com/ x.mp4 || true
say "end"
