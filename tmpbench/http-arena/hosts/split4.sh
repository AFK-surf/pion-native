# HOST_PROFILE=split4: as shared4, but with the server on CPUs 0 and 1 and the load generator on 2 and 3.
source "$SOURCE_DIR/hosts/shared4.sh"
export GCANNON_CPUS="2-3"
for _p in baseline limited-conn async latency-10k latency-1m; do
    IFS='|' read -r _a _b _c _d _e <<< "${PROFILES[$_p]}"
    PROFILES[$_p]="$_a|$_b|0-1|$_d|$_e"
done
