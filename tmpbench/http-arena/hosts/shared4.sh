# HOST_PROFILE=shared4: HttpArena's `lite` (four CPUs, nothing pinned) and the profiles that `lite` leaves out, with as
# many connections as HttpArena takes: for `async` on its own machine with four CPUs (rpi.sh), for the others on the large one.
source "$SOURCE_DIR/hosts/lite.sh"
PROFILES[async]="1|0||4096|async"
PROFILES[latency-10k]="1|0||1024|latency-10k"
PROFILES[latency-1m]="1|0||1024|latency-1m"
PROFILE_ORDER+=(latency-10k latency-1m async)
