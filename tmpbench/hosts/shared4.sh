# HOST_PROFILE=shared4: HttpArena's own `lite` (four CPUs, nothing pinned), and the three profiles `lite` leaves out.
# Their connections: `async` as in HttpArena's own profile for a machine with four CPUs (rpi.sh), the others as on its bench host.
source "$SOURCE_DIR/hosts/lite.sh"
PROFILES[async]="1|0||4096|async"
PROFILES[latency-10k]="1|0||1024|latency-10k"
PROFILES[latency-1m]="1|0||1024|latency-1m"
PROFILE_ORDER+=(latency-10k latency-1m async)
