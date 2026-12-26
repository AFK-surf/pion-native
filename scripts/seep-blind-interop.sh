#!/usr/bin/env bash
set -euo pipefail

cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
for tool in pionc rclone dufs versitygw curl python3; do
  command -v "$tool" >/dev/null || { printf 'Missing executable: %s\n' "$tool" >&2; exit 1; }
done

scratch="$(mktemp -d)"
pids=()
stop_servers() {
  local pid rc=0
  if [[ -z "${pids[0]:-}" ]]; then return; fi
  for pid in "${pids[@]}"; do
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    if ps -p "$pid" -o pid=,comm=; then
      printf 'Server process still running: %s\n' "$pid" >&2
      rc=1
    fi
  done
  pids=()
  return "$rc"
}
cleanup() {
  local rc=$?
  stop_servers || rc=1
  rm -r -- "$scratch"
  exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

port() {
  python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}
start() {
  local log=$1
  shift
  "$@" >"$log" 2>&1 &
  pids+=("$!")
}
ready() {
  local endpoint=$1 log=$2 pid=${pids[${#pids[@]}-1]}
  shift 2
  for _ in {1..50}; do
    if ! kill -0 "$pid" 2>/dev/null; then break; fi
    if curl --silent --max-time 1 --output /dev/null "$@" "$endpoint"; then return; fi
    sleep 0.1
  done
  tail -n 30 "$log" >&2
  return 1
}
run_suite() {
  local server=$1 filter=$2 log="$scratch/$1.test.log" rate
  shift 2
  if env SEEP_INTEROP_CONCURRENT_CREATE=1 "$@" pionc test packages/seep_blind_host --only-pkg --filter "$filter" >"$log" 2>&1; then
    cat "$log"
    rate="$(awk '/^SEEP_INTEROP_MBPS / { sub(/^put=/, "", $2); sub(/^get=/, "", $3); print $2, $3 }' "$log")"
    if [[ ! "$rate" =~ ^[0-9]+\ [0-9]+$ ]]; then
      printf '%s did not report upload and download throughput\n' "$server" >&2
      return 1
    fi
    read -r upload download <<< "$rate"
    printf '%-18s %-8s %12s %12s\n' "$server" PASS "$upload" "$download" >>"$scratch/summary"
  else
    cat "$log"
    printf '%-18s %-8s %12s %12s\n' "$server" FAIL - - >>"$scratch/summary"
    cat "$scratch/summary"
    return 1
  fi
}

unset SEEP_INTEROP_WEBDAV_URL SEEP_INTEROP_WEBDAV_RO_URL SEEP_INTEROP_S3_ENDPOINT
export TMPDIR="$scratch"
printf '%-18s %-8s %12s %12s\n' 'Server' 'Result' 'PUT MB/s' 'GET MB/s' >"$scratch/summary"
user=interop-user
password=interop-password
dav_test='WebDAV real server object contract'
mkdir "$scratch/rclone" "$scratch/dufs" "$scratch/versitygw"

address="127.0.0.1:$(port)"
start "$scratch/rclone.log" rclone --config /dev/null serve webdav "$scratch/rclone" --addr "$address" --user "$user" --pass "$password"
ready "http://$address/" "$scratch/rclone.log" --fail --user "$user:$password"
run_suite rclone "$dav_test" "SEEP_INTEROP_WEBDAV_URL=http://$address" \
  "SEEP_INTEROP_WEBDAV_USER=$user" "SEEP_INTEROP_WEBDAV_PASSWORD=$password"
stop_servers

rw_port="$(port)"
start "$scratch/dufs.log" dufs "$scratch/dufs" -A --bind 127.0.0.1 --port "$rw_port" --auth "$user:$password@/:rw"
ready "http://127.0.0.1:$rw_port/" "$scratch/dufs.log" --fail --user "$user:$password"
ro_port="$(port)"
start "$scratch/dufs-ro.log" dufs "$scratch/dufs" --bind 127.0.0.1 --port "$ro_port"
ready "http://127.0.0.1:$ro_port/" "$scratch/dufs-ro.log" --fail
# Multi-writer WebDAV storage requires atomic MOVE Overwrite: F. Dufs 0.49.0
# preserves Overwrite: F for sequential requests and can race concurrent moves.
printf '%s\n' 'dufs 0.49.0 MOVE Overwrite: F is non-atomic on concurrent writers'
run_suite dufs "$dav_test" SEEP_INTEROP_CONCURRENT_CREATE=0 "SEEP_INTEROP_WEBDAV_URL=http://127.0.0.1:$rw_port" \
  "SEEP_INTEROP_WEBDAV_RO_URL=http://127.0.0.1:$ro_port" \
  "SEEP_INTEROP_WEBDAV_USER=$user" "SEEP_INTEROP_WEBDAV_PASSWORD=$password"
stop_servers

address="127.0.0.1:$(port)"
access=interop-access
secret=interop-secret
bucket=interop-bucket
start "$scratch/versitygw.log" versitygw --access "$access" --secret "$secret" --port "$address" posix "$scratch/versitygw"
ready "http://$address/" "$scratch/versitygw.log"
curl --fail --silent --show-error --max-time 10 --aws-sigv4 'aws:amz:us-east-1:s3' \
  --user "$access:$secret" -X PUT "http://$address/$bucket"
run_suite versitygw 'S3 real server object contract' "SEEP_INTEROP_S3_ENDPOINT=http://$address" \
  "SEEP_INTEROP_S3_ACCESS_KEY=$access" "SEEP_INTEROP_S3_SECRET_KEY=$secret" "SEEP_INTEROP_S3_BUCKET=$bucket"
stop_servers

cat "$scratch/summary"
