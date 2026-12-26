# HOST_PROFILE=split4: the server on CPUs 0 and 1, the load generator on 2 and 3; otherwise as shared4.
source "$SOURCE_DIR/hosts/shared4.sh"
SERVER_CPUS="0-1"
GCANNON_CPUS="2-3"
export GCANNON_CPUS
for _p in baseline limited-conn async latency-10k latency-1m; do
    IFS='|' read -r _a _b _c _d _e <<< "${PROFILES[$_p]}"
    PROFILES[$_p]="$_a|$_b|$SERVER_CPUS|$_d|$_e"
done
