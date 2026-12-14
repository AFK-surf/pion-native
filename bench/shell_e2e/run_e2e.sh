#!/bin/sh
# End-to-end functional run of the whole shell stack on real sockets, files, SQLite and libopus,
# plus the Pion <-> Rust real-UDP QUIC interoperability matrix. Exits non-zero on any failure.
#   PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT_DIR=$(mktemp -d "${TMPDIR:-/tmp}/shell-e2e.XXXXXX")
trap 'rm -rf "$OUT_DIR"' EXIT
OUT_DIR="$OUT_DIR" sh "$DIR/build.sh" >/dev/null
P="$OUT_DIR/bin/shell_e2e_pion"
R="$OUT_DIR/bin/shell_e2e_rust"
same() { # name, then the command line both implementations run
  name=$1
  shift
  "$P" "$@" >"$OUT_DIR/p.out" 2>"$OUT_DIR/p.err" || { cat "$OUT_DIR/p.err" >&2; echo "FAIL $name (pion)"; exit 1; }
  "$R" "$@" >"$OUT_DIR/r.out" 2>"$OUT_DIR/r.err" || { cat "$OUT_DIR/r.err" >&2; echo "FAIL $name (rust)"; exit 1; }
  cmp -s "$OUT_DIR/p.out" "$OUT_DIR/r.out" || { diff "$OUT_DIR/p.out" "$OUT_DIR/r.out"; echo "FAIL $name (stdout differs)"; exit 1; }
  sed "s/^/  /" "$OUT_DIR/p.out"
  echo "OK   $name (pion and rust stdout identical)"
}
echo "==> Discovery, device, identity and local-system round trips (Pion only)"
mkdir -p "$OUT_DIR/state-proto"
"$P" protocols "$OUT_DIR/state-proto"
for g in x25519 x25519mlkem768; do
  same "quic-stream $g 4 MiB" quic-stream "$g" 4194304
  same "quic-hs $g 20 full handshakes" quic-hs "$g" 20
done
same "quic-dgram 2000 + rebind + echo" quic-dgram x25519mlkem768 2000 1000 1048576
same "relay-pipeline 256 x 16 KiB" relay-pipeline 256 16384
mkdir -p "$OUT_DIR/state-p" "$OUT_DIR/state-r"
"$P" storage "$OUT_DIR/state-p" "$OUT_DIR/opus.corpus" >"$OUT_DIR/p.out" 2>"$OUT_DIR/p.err" || { cat "$OUT_DIR/p.err"; exit 1; }
"$R" storage "$OUT_DIR/state-r" "$OUT_DIR/opus.corpus" >"$OUT_DIR/r.out" 2>"$OUT_DIR/r.err" || { cat "$OUT_DIR/r.err"; exit 1; }
cmp -s "$OUT_DIR/p.out" "$OUT_DIR/r.out" || { diff "$OUT_DIR/p.out" "$OUT_DIR/r.out"; echo "FAIL storage"; exit 1; }
sed "s/^/  /" "$OUT_DIR/p.out"
echo "OK   storage (pion and rust stdout identical; PCM SHA-256 pion=$(sed -n 's/.*"pcm_sha256":"\([0-9a-f]*\)".*/\1/p' "$OUT_DIR/p.err" | cut -c1-16) rust=$(sed -n 's/.*"pcm_sha256":"\([0-9a-f]*\)".*/\1/p' "$OUT_DIR/r.err" | cut -c1-16))"
echo "==> Real-UDP QUIC interop matrix"
python3 "$DIR/interop.py" --impl "pion=$P" --impl "rust=$R"
echo "ALL OK"
