# measure.sh PACK RAW: all of it on this machine, one after the other, some 20 minutes; a line of JSON for each part into RAW
set -eu
R=$2; cd "$1"; export LD_LIBRARY_PATH="$PWD/ffmpeg-linux-x86_64-slim/lib"; chmod +x swap
python3 -I - >"$R" <<'PY'
import json, os, re
c = open('/proc/cpuinfo').read()
m = open('/proc/meminfo').read()
print(json.dumps({'what': 'machine', 'cpu': re.search(r'model name\s*: (.*)', c)[1], 'processors': c.count('processor\t'),
                  'cores': re.search(r'cpu cores\s*: (.*)', c)[1], 'mib': int(re.search(r'MemTotal:\s*(\d+)', m)[1]) // 1024,
                  'pages': open('/sys/kernel/mm/transparent_hugepage/enabled').read().strip(), 'load': os.getloadavg()}))
PY
long() { ./swap "$@" >>"$R"; }
short() { # FILM CORES TIMES: whole programs, 16 pictures of each film
    for i in $(seq "$3"); do
        [ $((i % 2)) = 1 ] && order="1 0 0 1" || order="0 1 1 0"
        for one in $order; do ./swap "$1" "$2" short 16 "$one" >>"$R"; done
    done
}
long hdr4k.mp4 0 2 6 8 # what the machine has: 4 processors
long avc4k.mp4 0 2 8 8
long hdr4k.mp4 8 2 6 6 # the rule believes in 8, and so in twice as many threads
long avc4k.mp4 8 2 8 6
short avc4k.mp4 0 5
short avc4k.mp4 8 5
short hdr4k.mp4 0 3
grep -c . "$R"; free -m
