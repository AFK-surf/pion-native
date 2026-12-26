# prepare.sh OUT: two films, the package's own build of FFmpeg and the program, the same for all machines
set -eu
H=$(cd "$(dirname "$0")" && pwd); mkdir -p "$1"; cd "$1"
again() { "$@" || { sleep 5; "$@"; } || { sleep 20; "$@"; }; }
again sudo apt-get -qq update
again sudo apt-get -qq install -y --no-install-recommends ffmpeg >/dev/null
film() { timeout 200 ffmpeg -hide_banner -v error -nostdin -y -ss 10 -i "https://repo.jellyfin.org/test-videos/$2" -t 5 -map 0:v:0 -c copy "$1"; }
again film avc4k.mp4 "SDR/AVC/Test%20Jellyfin%204K%20AVC%2040M.mp4"
again film hdr4k.mp4 "HDR/HDR10/HEVC/Test%20Jellyfin%204K%20HEVC%20HDR10%2040M.mp4"
A=ffmpeg-linux-x86_64-slim.tar.xz
again curl -fsSLO "https://github.com/AFK-surf/pion-native/releases/download/ffmpeg-bundled-9.0.3-6/$A"
echo "1292a1ce7cecd4059c725dd7fb2129d93daaef1caac5f9ffd3712f162110dfda  $A" | sha256sum -c -
tar xJf "$A"; rm "$A"
sh "$H/build.sh" "$PWD/ffmpeg-linux-x86_64-slim" "$PWD/swap"
for f in avc4k hdr4k; do
    ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,r_frame_rate,nb_frames,color_transfer -of csv=p=0 $f.mp4
done
ls -l
