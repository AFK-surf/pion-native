#!/bin/sh
# `pionc run --profile` has to tell of a task who called whom, as of a thread: sh profile.sh <pionc> <a file for what it tells>.
# Not on Windows, where it takes no samples.
set -eu
unset PION_RT_LIB # names a runtime that tells nothing, where it is set, as in CI. `pionc` has another one for this
PION_AIO_FIBERS_DO=profile "$1" run --profile --profile-out "$2" "$(dirname "$0")" >"$2.said" 2>&1 || { cat "$2.said"; exit 1; }
python3 -I - "$2" <<'P'
import json, sys
told = json.load(open(sys.argv[1]))
none = {"self_cpu_pct": 0, "cum_cpu_pct": 0, "self_alloc_bytes": 0, "cum_alloc_bytes": 0}
spin, below, works = (next((f for f in told["top_functions"] if f["name"] == n), none) for n in ("spin", "spin_below", "works"))
samples, lost = told["total_cpu_samples"], told["incomplete_stacks"]["cpu"]
print(f"profile: {samples} samples, {lost} of them without all callers. {spin['self_cpu_pct']} % in `spin`, {works['cum_cpu_pct']} % in `works` and below")
print(f"profile: `works` allocates {works['self_alloc_bytes']} bytes, `spin_below` {below['self_alloc_bytes']}, both {works['cum_alloc_bytes']}")
ok = samples >= 20 and lost * 10 <= samples and spin["self_cpu_pct"] > 80 and (works["cum_cpu_pct"] or 0) >= spin["self_cpu_pct"] - 10
ok = ok and works["cum_alloc_bytes"] == works["self_alloc_bytes"] + below["self_alloc_bytes"] > works["self_alloc_bytes"] > 0
sys.exit(not ok)
P
