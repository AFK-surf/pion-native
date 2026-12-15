# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

All eight `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`, `keyring`,
`audio_loopback`, `zstd`), the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`,
`http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`,
`portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) and the standard library's `json`
and `dial` are linked into **one** Pion program (`pion/`). It runs on real OS sockets, files,
SQLite, libzstd, libopus and the system audio and keychain libraries. A Rust twin (`rust/`) does
the benchmarked workloads with the crates a Rust shell uses. Both print byte-identical
stdout, and every run is checked for that.

Compression goes through the C libzstd on both sides: `zstd` from this repository on the Pion side
(the system library), the `zstd` crate on the Rust side (which builds the libzstd it bundles,
1.6.0 for `zstd-sys` 2.2.0). Both use level 3 with a 2 MiB window (`window_log = 21`). With the
same libzstd version the compressed bytes are identical (965,527 B for the 16 MiB upload and
2,009,395 B for the relay pipeline on a host with libzstd 1.5.7); the benchmark host below has the
system libzstd 1.5.5, whose output differs by 0.20% and 0.05% (see "Same compression on both
sides"). Each side decodes the other's output in the interop matrix.

This directory is not a workspace member. The default `pionc check|test .` and CI never build it.
Use the published `AFK-surf/pion@d73fd5ed` toolchain pinned by CI, with its installed
`share/pion/std` or a matching checkout in `PION_SRC`. The first build needs network access.
The 24 Git entries in `pion/pion.lock` include `crypto` 0.8.4, `iroh_endpoint` 0.3.5, `quic` 0.3.11,
`updater` 0.3.6 and `flate` 0.1.6. The last two share a commit, which also supplies
`semver` through a sibling path. Root pins keep `asn1`, `mlkem768`, `mlkem_core` and
`sha3` at the `tls13-v0.6.5` commit across consumers, including `tls13` 0.6.6 and
`crypto_accel` 0.1.15. Check for duplicate packages with `pionc check --json` and
`pionc lint --json` in `pion/`.

```sh
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh        # functional run + Pion <-> Rust interop matrix
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh 9    # head-to-head, 1 warm-up + 9 alternating rounds
```

`build.sh` builds into a fresh temporary directory: `pionc build --release`, then
`cargo build --release --locked` (`opt-level = 3`, `lto = "fat"`, `codegen-units = 1`,
`panic = "abort"`). It also builds the 404-packet Opus corpus with `packages/opus/bench`.
Nothing is written inside the worktree. On Linux, `bench_compare.py` also builds `rss_spawn.c` (a
fork + exec trampoline) in a temporary directory to read each program's own peak RSS.

`bench_compare.py` refuses to report a run that does not hold up:

- every run of every implementation must print every phase its workload declares (`WORKLOADS`);
  a missing phase aborts the run instead of dropping a table row;
- on the two compression workloads every run must report its zstd output bytes, the same count in
  every round of an implementation, between 1 byte and the plain bytes moved, and within 5%
  (`--max-compressed-skew`) of the Rust count, so both sides provably do the same work;
- on the two `quic-hs` workloads every run must report `resumed` = 0 (no TLS session resumed,
  see "Handshake fairness");
- on Linux, before measuring, the trampoline must read `/bin/true`'s own peak RSS (under 16 MiB;
  1,280 KiB in the run below) and not the runner's;
- the report ends with a **North-Star** line for every implementation other than the baseline (in
  `--impl` order): the worst steady-state phase ratio, which workload and phase it is, and the
  range over all steady-state phases (in the JSON as `north_star_by_impl`; `north_star` keeps the
  first implementation's line); a steady-state phase without a positive median aborts the run.

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (the system libzstd; level 3, 2 MiB window, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), the bundled libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `quic-hs <group> <n>` | `n` sequential connections in one process, each a full TLS 1.3 handshake on a fresh server endpoint and fresh sockets (built before the connection's clock starts), closed as soon as the handshake is confirmed. Both TLS configurations are built once, in `setup`; `handshakes_us` sums the `n` handshake times. The Pion `tls13` server issues no session ticket and its client offers no PSK | same, with session resumption turned off on both rustls sides (see "Handshake fairness") |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.13: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
| `serve [port]` / `connect <port> <group> <upload> <n> <rebind_at> <echo>` | one side per process, for the interop matrix | same |

Every QUIC connection uses TLS 1.3 with `TLS_AES_128_GCM_SHA256` and an Ed25519 certificate
checked against its CA. The client offers exactly one key-exchange group, so a completed
handshake proves that group was negotiated. The Pion server also logs the group it negotiated.

## Handshake fairness (TLS session resumption)

rustls turns session resumption on by default: a `ClientConfig` keeps an in-memory cache of 256
sessions and offers a PSK on the next connection to the same server name, and a `ServerConfig`
sends two NewSessionTickets after every handshake. The Pion side has neither (the `tls13` server
sends no ticket, the client never offers a PSK), so a Rust client that reused its configuration
across connections would run resumed handshakes (no certificate, no CertificateVerify) against
Pion's full ones and flatter Rust's handshake ratio.

What was checked and changed at the Wave 7 revision:

- **The existing workloads could not resume, before or after.** `quic-stream`, `quic-dgram`,
  `serve` / `connect` each build one `ClientConfig` and make exactly one connection per process,
  so the client never holds a ticket. The Rust server did send its two tickets, which only added
  work on the Rust side.
- **Both rustls sides now disable resumption explicitly** (`quic_e2e.rs`: client
  `resumption = Resumption::disabled()`, server `send_tls13_tickets = 0`), so both sides do the
  same handshake work, and a later change that reuses a configuration cannot turn it on unnoticed.
  In every workload only the client authenticates its peer (the server's Ed25519 certificate
  against the CA, plus its CertificateVerify); there is no client certificate on either side.
- **`quic-hs` reuses both configurations across its connections**, the case where resumption
  would matter. Every rustls server configuration (benchmark or not) stores its sessions through
  a counting wrapper: a lookup that finds a session (`get` / `take`, i.e. a client PSK the server
  knows) is a resumption candidate, and `quic-hs` reports their number as `resumed` (the Pion
  server has no session store and reports 0). `bench_compare.py` checks every `quic-hs` run,
  warm-up included, and refuses the result unless `resumed` is the integer 0.
- **Positive control:** `shell_e2e_rust quic-hs <group> 200 rustls-defaults` keeps the rustls
  defaults (tickets on, client session cache shared by the connections); the benchmark never runs
  it. On the benchmark host it resumes 199 of 200 connections for both groups (every connection
  after the first), so the counter does see resumption, while the benchmark configuration reports
  0 on both sides (logs: `resumption_posctrl.log`, `resumption_negctrl.log` in the evidence of
  the Wave 7 revision). Re-run at the Wave 8 revision with the same Rust twin (which later revisions
  did not change): 199 of 200 again for both groups, and 0 in the benchmark configuration (both in
  one log, `resumption_posctrl.log`, in that revision's evidence).

### Handshake end point (fixed at the Wave 7 revision)

Up to the revision before Wave 7 the two sides did not stop the handshake clock at the same point.
The Pion client stops it at `HandshakeConfirmed` (TLS done and `HANDSHAKE_DONE` received); the
Rust client stopped it at the first of `Connected` / `HandshakeConfirmed`, and `noq-proto` raises
`Connected` one step earlier, before `HANDSHAKE_DONE`. Both sides also used the time read at the
start of the loop turn, before the packet that ended the handshake was processed. Both sides now stop the clock only at `HandshakeConfirmed`, reading a
fresh monotonic time after the packet that confirmed it has been processed, and a `quic-hs`
connection that closes without a confirmed handshake fails the run. This moves Rust's handshake
times up (its single handshakes and `quic-hs`), so the handshake ratios of revisions before Wave 7
are not comparable with the ones below. With the old end point a first run of the Wave 7
`quic-hs` showed 0.35x–0.37x and single handshakes at 0.61x–0.69x; with the same end point on
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.9990×–1.0913× and 1.19×–1.36×
now on the Xeon host (tables below).

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On Xeon all 32 combinations passed. A, B, Rust and a fourth
control (a stripped copy of A, used only for interop) each ran as server
and client with both key exchange groups. Within each group:

- the client's stdout is byte-identical across all pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (the system libzstd's frames decoded by the
  Rust crate's libzstd, and the reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

A is [`7f071516`](https://github.com/AFK-surf/pion-native/commit/7f0715162761c663481cff3fd0310d8c567d7447) with `pionc` `19f9f746`, `crypto_accel` 0.1.14,
`quic` 0.3.9 and `iroh_endpoint` 0.3.3. B uses `pionc` `d73fd5ed`, `crypto_accel` 0.1.15,
`quic` 0.3.11 and `iroh_endpoint` 0.3.5. The fixtures and Rust twin are unchanged.
A/B measures the four updates together.
Both Pion builds use published Linux x86-64 toolchains with `--release`.
Rust uses `--release` with fat LTO. X means X25519 and PQ means X25519MLKEM768.

Run `build.sh` on B and build A with its compiler and lockfile. Set `A` to A's
executable and `OUT_DIR` to the directory printed by B's build. From this directory run

```sh
python3 bench_compare.py --impl "A=$A" --impl "B=$OUT_DIR/bin/shell_e2e_pion" \
  --impl "rust=$OUT_DIR/bin/shell_e2e_rust" --corpus "$OUT_DIR/opus.corpus" \
  --warmup 1 --rounds 9 --json-out bench.json
```

One warm-up per workload in A, B, Rust order precedes nine measured rounds,
starting with Rust, B, A and reversing each round. All 210 runs passed the
byte-for-byte stdout check. Time cells show median [min, nearest-rank P95] in ms.
P95 is the maximum of nine observations. Each timing ratio cell gives the ratio of medians
(percentage relative to 1), then the median [min, P95] of the nine within-round
ratios. Above 1 favors B. A range crossing 1 means the lead changed.
Process wall and CPU times use the individual 0.01 ms readings in `bench.json`.
Phase times use each program's own microsecond or nanosecond counters.

- Setup includes different RNG initialization paths. Rust uses CPU jitter and
  Pion uses a deterministic counter. Both endpoints do full handshakes.
- Upload includes zstd compression, transfer, decompression and digest verification.
  The 256 KiB echo clock includes the preceding 10 MB DATAGRAM digest.
  Subtracting `digest_us` from `echo_us` within each round isolates the stream.
- Storage includes fsync waits, a Tokio runtime start on the Rust netwatch path
  and different Opus decoders (system libopus vs opus-rs). PCM hashes can differ.

### Xeon

B completed 10,000 DATAGRAM echoes in 123.582 ms, down from 126.747 ms in A.
B beat A in all nine rounds (paired median 1.0323×) and Rust in two.
Rust took 120.909 ms (Rust/B 0.9784×). The 256 KiB stream alone took
5.118 ms in B and 5.164 ms in Rust. The ratio of medians favored B (1.0090×)
while the paired median favored Rust (0.9947×).

Two short phases slowed down in all nine pairs. Netwatch rose from 141.0 to
147.7 μs and the initial DATAGRAM handshake from 755 to 779 μs. Rust took
10.23× and 1.36× as long as B, respectively. For 200 PQ handshakes B took
155.894 ms versus A's 155.141 ms. A/B was 0.9952× (−0.48%), with paired
ratios on both sides of 1 [0.9861, 1.0368]. B lost six of the nine pairs.

The two statistics also disagree on A/B for DATAGRAM setup and digest,
200 X handshakes (phase, wall and CPU), SQLite and Opus. In each case except
Opus the ratio of medians favors B and the paired median favors A. For the
relay handshake, as for the stream alone, the ratio of medians favors B
and the paired median favors Rust.

The stripped executable grew from 2,163,080 to 2,175,368 bytes (+12,288 bytes,
+0.57%). B was 5,312,856 bytes smaller than Rust (7,488,224 bytes), a 70.95%
reduction. Peak RSS exceeded Rust's for relay and storage.

In B, the `ClientSide::on_datagram` fast loop has no `jae` bounds checks
and no conditional jumps crossing a 32-byte boundary. The fallback retains
both checks. A separate `je` elsewhere in the function crosses a boundary.

GNU `objdump -d` shows A checking both byte loads at `0x15f186` and
`0x15f194`. B tests both lengths against 999 before entering the fast path.
The loop occupies `0x164440` through `0x16445d`, with `jne` at `0x16444e`
and `jl` at `0x16445c`. The fallback checks are at `0x164396` and `0x1643a4`.
Outside the loop, `je` at `0x16457f` straddles a boundary and `jge` at
`0x16431a` ends exactly at one.

Intel Xeon CPU @ 2.20 GHz, 12 logical CPUs, Linux x86-64, GNU ld 2.42,
rustc 1.100.1, SQLite 3.45.1, system libzstd 1.5.5 and libopus 1.4.
One-minute load averages were 2.07 before and 1.77 after measurement.
The CPU cgroup recorded zero throttled periods and zero throttled microseconds.
Both uploads produced 967,499 compressed bytes in A and B versus 965,527
in Rust. Relay produced 2,010,425 versus 2,009,395 bytes.

The latest AMD EPYC results remain those of `4d56f1dd`. No EPYC instance was available for this run.

#### Whole process (ms)

| Workload | A | B | Rust | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| Upload X · WALL | 110.0800 [108.8000, 112.4700] | 109.6600 [108.1500, 112.0200] | 201.8900 [200.9700, 204.8000] | 1.0038× (+0.38%) · 1.0058 [0.9818, 1.0227] | 1.8411× (+84.11%) · 1.8435 [1.8043, 1.8664] |
| Upload X · CPU | 105.2300 [104.4700, 107.1100] | 104.8900 [103.8600, 106.6300] | 200.8400 [199.8600, 203.5800] | 1.0032× (+0.32%) · 1.0065 [0.9809, 1.0212] | 1.9148× (+91.48%) · 1.9184 [1.8843, 1.9338] |
| Upload PQ · WALL | 110.3600 [109.0800, 113.2000] | 110.1800 [108.6700, 112.6200] | 202.0500 [201.0500, 204.0100] | 1.0016× (+0.16%) · 1.0052 [0.9868, 1.0235] | 1.8338× (+83.38%) · 1.8423 [1.7979, 1.8504] |
| Upload PQ · CPU | 105.9700 [104.7600, 107.8400] | 105.7900 [104.3600, 107.1900] | 200.8800 [199.8400, 202.8700] | 1.0017× (+0.17%) · 1.0042 [0.9958, 1.0165] | 1.8989× (+89.89%) · 1.9064 [1.8776, 1.9165] |
| DATAGRAM · WALL | 175.7800 [174.4800, 187.8800] | 172.5200 [170.2700, 174.8200] | 242.9800 [239.0200, 247.4500] | 1.0189× (+1.89%) · 1.0234 [1.0034, 1.0848] | 1.4084× (+40.84%) · 1.4116 [1.3817, 1.4287] |
| DATAGRAM · CPU | 174.6600 [173.2500, 186.8200] | 171.3900 [169.1500, 173.7000] | 241.8900 [237.7600, 246.2000] | 1.0191× (+1.91%) · 1.0238 [1.0039, 1.0863] | 1.4113× (+41.13%) · 1.4142 [1.3838, 1.4316] |
| 200 X · WALL | 129.2400 [128.4900, 132.1200] | 128.7700 [128.5200, 130.4600] | 188.1300 [187.1700, 191.9700] | 1.0036× (+0.36%) · 0.9992 [0.9894, 1.0266] | 1.4610× (+46.10%) · 1.4635 [1.4444, 1.4798] |
| 200 X · CPU | 128.1100 [127.3500, 130.9700] | 127.6000 [127.3000, 129.2400] | 186.9900 [186.0000, 190.7500] | 1.0040× (+0.40%) · 0.9996 [0.9900, 1.0267] | 1.4654× (+46.54%) · 1.4673 [1.4487, 1.4845] |
| 200 PQ · WALL | 175.6300 [174.9800, 182.5500] | 176.6400 [175.4300, 178.3900] | 224.4900 [223.0400, 231.7200] | 0.9943× (-0.57%) · 0.9954 [0.9819, 1.0400] | 1.2709× (+27.09%) · 1.2709 [1.2540, 1.3116] |
| 200 PQ · CPU | 174.4600 [173.7900, 181.3700] | 175.4200 [174.3100, 177.1500] | 223.4000 [221.8900, 230.5900] | 0.9945× (-0.55%) · 0.9950 [0.9826, 1.0396] | 1.2735× (+27.35%) · 1.2726 [1.2562, 1.3145] |
| Relay · WALL | 210.3200 [206.9800, 217.9700] | 209.9000 [205.1500, 218.0200] | 294.3400 [291.6800, 297.6100] | 1.0020× (+0.20%) · 1.0082 [0.9524, 1.0394] | 1.4023× (+40.23%) · 1.4102 [1.3427, 1.4501] |
| Relay · CPU | 209.0900 [205.8400, 216.8000] | 208.6900 [203.9200, 216.8300] | 293.1400 [290.4300, 296.2900] | 1.0019× (+0.19%) · 1.0082 [0.9521, 1.0400] | 1.4047× (+40.47%) · 1.4140 [1.3444, 1.4528] |
| Storage · WALL | 402.9600 [393.9300, 421.0000] | 402.9900 [390.5000, 419.7800] | 432.2900 [422.0300, 459.9000] | 0.9999× (-0.01%) · 0.9886 [0.9689, 1.0521] | 1.0727× (+7.27%) · 1.0769 [1.0298, 1.1283] |
| Storage · CPU | 86.2400 [85.1400, 86.5100] | 86.6700 [85.2800, 87.3000] | 121.8000 [121.4300, 124.8900] | 0.9950× (-0.50%) · 0.9956 [0.9869, 1.0067] | 1.4053× (+40.53%) · 1.4064 [1.3933, 1.4373] |

#### Peak RSS across nine rounds (decimal MB)

| Peak MB | A | B | Rust | stdout SHA-256 prefix |
|---|---:|---:|---:|---|
| Upload X | 11.796 | 11.796 | 12.714 | 4854b646c9fb57a4 |
| Upload PQ | 11.928 | 11.928 | 12.845 | 927aa6f5fac6e363 |
| DATAGRAM | 6.029 | 6.029 | 7.995 | 945e8bfe910dcb69 |
| 200 X | 5.243 | 5.243 | 7.471 | 335172aceb925e61 |
| 200 PQ | 5.243 | 5.243 | 7.602 | 14546638f04afe06 |
| Relay | 12.059 | 12.190 | 11.141 | 64bbdb1fb15bf815 |
| Storage | 9.265 | 9.208 | 8.782 | 1c93dceefcf99084 |

#### Phases (ms)

| Workload | A | B | Rust | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| Upload X · setup | 4.4100 [4.3900, 4.5450] | 4.2180 [4.0770, 4.3080] | 53.4130 [53.2720, 53.9520] | 1.0455× (+4.55%) · 1.0461 [1.0304, 1.1148] | 12.6631× (+1166.31%) · 12.6382 [12.3658, 13.2333] |
| Upload X · handshake | 0.7740 [0.7610, 0.8670] | 0.8080 [0.7590, 0.8340] | 1.0440 [1.0300, 1.0730] | 0.9579× (-4.21%) · 0.9938 [0.9185, 1.0586] | 1.2921× (+29.21%) · 1.3004 [1.2482, 1.3887] |
| Upload X · upload | 100.9390 [99.7470, 103.2170] | 100.6810 [99.4580, 103.0760] | 144.1100 [143.2720, 147.1200] | 1.0026× (+0.26%) · 1.0036 [0.9793, 1.0218] | 1.4314× (+43.14%) · 1.4341 [1.4028, 1.4533] |
| Upload PQ · setup | 4.4040 [4.3620, 4.4500] | 4.2410 [3.9950, 4.2550] | 53.4970 [53.3400, 53.8770] | 1.0384× (+3.84%) · 1.0384 [1.0280, 1.0966] | 12.6142× (+1161.42%) · 12.6598 [12.5575, 13.3517] |
| Upload PQ · handshake | 1.0520 [1.0370, 1.1470] | 1.0800 [1.0660, 1.1150] | 1.2900 [1.2650, 1.4050] | 0.9741× (-2.59%) · 0.9768 [0.9427, 1.0740] | 1.1944× (+19.44%) · 1.1944 [1.1623, 1.3155] |
| Upload PQ · upload | 101.1390 [99.8720, 103.8920] | 100.9800 [99.7320, 103.3400] | 143.9960 [143.2680, 145.5710] | 1.0016× (+0.16%) · 1.0034 [0.9864, 1.0229] | 1.4260× (+42.60%) · 1.4299 [1.3967, 1.4399] |
| DATAGRAM · setup | 0.2470 [0.2020, 0.2740] | 0.2420 [0.2150, 0.2660] | 51.3170 [51.2410, 51.7580] | 1.0207× (+2.07%) · 0.9844 [0.9140, 1.1322] | 212.0537× (+21105.37%) · 213.1405 [194.5789, 238.3302] |
| DATAGRAM · handshake | 0.7550 [0.7380, 0.7670] | 0.7790 [0.7550, 0.8350] | 1.0580 [1.0130, 1.0950] | 0.9692× (-3.08%) · 0.9753 [0.9114, 0.9871] | 1.3582× (+35.82%) · 1.3437 [1.2671, 1.4093] |
| DATAGRAM · 10,000 echoes | 126.7470 [125.6250, 137.2300] | 123.5820 [121.6920, 125.8760] | 120.9090 [117.1040, 125.0480] | 1.0256× (+2.56%) · 1.0323 [1.0069, 1.1054] | 0.9784× (-2.16%) · 0.9833 [0.9502, 1.0072] |
| DATAGRAM · echo + digest | 44.1400 [43.9690, 50.8880] | 43.9020 [43.7360, 44.3740] | 66.7050 [66.1480, 66.8510] | 1.0054× (+0.54%) · 1.0056 [0.9937, 1.1591] | 1.5194× (+51.94%) · 1.5128 [1.4907, 1.5281] |
| DATAGRAM · digest | 38.8050 [38.6720, 45.2770] | 38.7600 [38.6680, 39.0300] | 61.4490 [61.0700, 61.6070] | 1.0012× (+0.12%) · 0.9998 [0.9942, 1.1674] | 1.5854× (+58.54%) · 1.5844 [1.5647, 1.5925] |
| DATAGRAM · echo less digest | 5.3770 [5.1590, 5.6110] | 5.1180 [5.0610, 5.5760] | 5.1640 [5.0320, 5.3070] | 1.0506× (+5.06%) · 1.0510 [0.9510, 1.0963] | 1.0090× (+0.90%) · 0.9947 [0.9261, 1.0362] |
| 200 X · setup | 0.0580 [0.0510, 0.0650] | 0.0630 [0.0580, 0.0660] | 51.3670 [51.1180, 52.0760] | 0.9206× (-7.94%) · 0.8906 [0.8030, 1.0656] | 815.3492× (+81434.92%) · 826.6032 [775.5455, 881.3448] |
| 200 X · handshakes | 110.2700 [109.7940, 112.5490] | 110.1690 [109.8910, 111.3970] | 120.2260 [119.8320, 123.8710] | 1.0009× (+0.09%) · 0.9986 [0.9890, 1.0237] | 1.0913× (+9.13%) · 1.0938 [1.0828, 1.1155] |
| 200 PQ · setup | 0.0530 [0.0470, 0.0650] | 0.0620 [0.0580, 0.0660] | 51.2740 [51.1830, 52.0960] | 0.8548× (-14.52%) · 0.8966 [0.7581, 1.0484] | 827.0000× (+82600.00%) · 828.1935 [775.8333, 885.9483] |
| 200 PQ · handshakes | 155.1410 [154.8410, 160.9770] | 155.8940 [155.0840, 157.6140] | 155.7360 [154.5210, 161.5160] | 0.9952× (-0.48%) · 0.9952 [0.9861, 1.0368] | 0.9990× (-0.10%) · 0.9981 [0.9879, 1.0365] |
| Relay · setup | 4.2730 [4.0120, 4.3790] | 4.1390 [3.8540, 4.2270] | 2.2230 [2.2000, 2.2360] | 1.0324× (+3.24%) · 1.0389 [0.9822, 1.0810] | 0.5371× (-46.29%) · 0.5364 [0.5290, 0.5732] |
| Relay · handshake | 0.0880 [0.0770, 0.1070] | 0.0830 [0.0780, 0.1030] | 0.0850 [0.0760, 0.0960] | 1.0602× (+6.02%) · 1.0440 [0.7573, 1.2442] | 1.0241× (+2.41%) · 0.9753 [0.9320, 1.0465] |
| Relay · transfer | 202.0040 [199.0340, 209.6180] | 201.8000 [197.4000, 210.1370] | 288.9160 [286.2350, 292.1430] | 1.0010× (+0.10%) · 1.0083 [0.9491, 1.0417] | 1.4317× (+43.17%) · 1.4395 [1.3669, 1.4800] |
| Storage · netwatch | 0.1410 [0.1364, 0.2424] | 0.1477 [0.1374, 0.3570] | 1.5112 [1.4251, 2.2299] | 0.9544× (-4.56%) · 0.9732 [0.6789, 0.9978] | 10.2296× (+922.96%) · 10.1859 [6.2454, 15.4426] |
| Storage · fs_ops | 335.7684 [327.1366, 354.1054] | 336.6645 [324.4327, 352.7975] | 340.0216 [328.9062, 363.6180] | 0.9973× (-0.27%) · 0.9868 [0.9669, 1.0625] | 1.0100× (+1.00%) · 1.0073 [0.9638, 1.0686] |
| Storage · SQLite | 28.5194 [27.7459, 29.0043] | 27.9109 [27.1881, 29.6669] | 29.4333 [27.8811, 31.2351] | 1.0218× (+2.18%) · 0.9941 [0.9624, 1.0668] | 1.0545× (+5.45%) · 1.0383 [0.9744, 1.1203] |
| Storage · Opus | 34.7010 [34.5361, 35.1301] | 34.7395 [34.5323, 35.2850] | 59.2712 [58.9109, 59.4545] | 0.9989× (-0.11%) · 1.0010 [0.9834, 1.0163] | 1.7062× (+70.62%) · 1.7067 [1.6850, 1.7212] |

#### DATAGRAM echoes by round

All three implementations reported zero retransmissions in every measured round.

| Round | A ms | B ms | Rust ms | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| 1 | 126.601 | 123.982 | 120.909 | 1.0211 | 0.9752 |
| 2 | 125.625 | 121.692 | 119.664 | 1.0323 | 0.9833 |
| 3 | 126.747 | 125.876 | 125.048 | 1.0069 | 0.9934 |
| 4 | 126.768 | 123.464 | 124.090 | 1.0268 | 1.0051 |
| 5 | 137.230 | 124.145 | 125.035 | 1.1054 | 1.0072 |
| 6 | 125.753 | 122.147 | 120.944 | 1.0295 | 0.9902 |
| 7 | 128.214 | 123.582 | 117.789 | 1.0375 | 0.9531 |
| 8 | 128.862 | 124.715 | 118.508 | 1.0333 | 0.9502 |
| 9 | 125.905 | 121.874 | 117.104 | 1.0331 | 0.9609 |

### CPU samples on Xeon

Five alternating A/B pairs per scenario produced matching program output
after removing the compiler's profile summary. Each report used CPU mode only.
The timing tables above come from separate unprofiled runs.

Run each compiler with its matching source tree. For the handshake runs, replace the DATAGRAM
arguments with `quic-hs x25519 200` and `quic-hs x25519mlkem768 200`.
The DATAGRAM profile includes the digest and omits the echo stream.

```sh
env -u PION_RT_LIB PION_PROF_MODES=1 pionc run --release --profile=cpu --profile-out dg.json \
  bench/shell_e2e/pion -- quic-dgram x25519 10000 5000 0
```

The tables pool self samples across the five runs per build using
`profile_attr.py`. Table percentages exclude profiler frames. The counts
above each table use the full sample total. The function rankings omit
the shell fixture and unresolved `[external]` samples.

For DATAGRAM, fixture samples fell from 154 to 134 (−12.99%), AES-GCM
including header protection from 83 to 72 (−13.25%), and `quic` from
76 to 67 (−11.84%). RC held at 55. The AES-GCM bucket includes eight
`finish_fused_tag` samples in B. SHA-256 includes the fixture's digest.
The top three named functions outside the fixture were `sha256_avx2`,
`pion_crypto_accel_seal_fused` and `pion_crypto_accel_open_fused`.

#### 200 X

A recorded 659 samples, including 0 profiler frames (0.00%).
`pion_prof_on_reserved_add` accounted for 0 (0.00% of all samples).
`pion_prof_on_reserved_sub` accounted for 0 (0.00% of all samples).
`finish_fused_tag` accounted for 0 (0.00% of all samples).

B recorded 665 samples, including 0 profiler frames (0.00%).
`pion_prof_on_reserved_add` accounted for 0 (0.00% of all samples).
`pion_prof_on_reserved_sub` accounted for 0 (0.00% of all samples).
`finish_fused_tag` accounted for 3 (0.45% of all samples).

| Self samples | A | B |
|---|---:|---:|
| Curve25519: X25519 + Ed25519 (C) | 274 (41.58%) | 258 (38.80%) |
| SHA-256 / HMAC / HKDF (C) | 104 (15.78%) | 100 (15.04%) |
| kernel / libc / udp bridge | 77 (11.68%) | 95 (14.29%) |
| RC inc/dec/destroy (#811) | 72 (10.93%) | 52 (7.82%) |
| quic | 30 (4.55%) | 33 (4.96%) |
| tls13 | 22 (3.34%) | 31 (4.66%) |
| other runtime / C | 19 (2.88%) | 28 (4.21%) |
| crypto | 23 (3.49%) | 24 (3.61%) |
| allocator | 14 (2.12%) | 18 (2.71%) |
| asn1 | 4 (0.61%) | 8 (1.20%) |
| AES-128-GCM + header protection (C) | 9 (1.37%) | 7 (1.05%) |
| udp | 5 (0.76%) | 5 (0.75%) |
| crypto_accel | 2 (0.30%) | 4 (0.60%) |
| shell_e2e | 4 (0.61%) | 2 (0.30%) |
| unlisted | 0 (0.00%) | 0 (0.00%) |

| Top non-fixture functions in B | A | B |
|---|---:|---:|
| `x25519_fe64` (external) | 96 (14.57%) | 96 (14.44%) |
| `sha256_avx2` (external) | 88 (13.35%) | 83 (12.48%) |
| `ed64_verify_core` (external) | 79 (11.99%) | 75 (11.28%) |
| `ge64_scalarmult_base` (external) | 38 (5.77%) | 30 (4.51%) |
| `pion_destroy` (runtime_rc) | 21 (3.19%) | 24 (3.61%) |

#### 200 PQ

A recorded 902 samples, including 0 profiler frames (0.00%).
`pion_prof_on_reserved_add` accounted for 0 (0.00% of all samples).
`pion_prof_on_reserved_sub` accounted for 0 (0.00% of all samples).
`finish_fused_tag` accounted for 0 (0.00% of all samples).

B recorded 905 samples, including 1 profiler frame (0.11%).
`pion_prof_on_reserved_add` accounted for 0 (0.00% of all samples).
`pion_prof_on_reserved_sub` accounted for 1 (0.11% of all samples).
`finish_fused_tag` accounted for 1 (0.11% of all samples).

| Self samples | A | B |
|---|---:|---:|
| Curve25519: X25519 + Ed25519 (C) | 293 (32.48%) | 286 (31.64%) |
| ML-KEM-768 (C) | 131 (14.52%) | 134 (14.82%) |
| SHA-256 / HMAC / HKDF (C) | 123 (13.64%) | 117 (12.94%) |
| kernel / libc / udp bridge | 89 (9.87%) | 116 (12.83%) |
| RC inc/dec/destroy (#811) | 75 (8.31%) | 66 (7.30%) |
| quic | 47 (5.21%) | 42 (4.65%) |
| other runtime / C | 35 (3.88%) | 39 (4.31%) |
| tls13 | 22 (2.44%) | 34 (3.76%) |
| allocator | 29 (3.22%) | 28 (3.10%) |
| crypto | 28 (3.10%) | 17 (1.88%) |
| AES-128-GCM + header protection (C) | 7 (0.78%) | 9 (1.00%) |
| asn1 | 10 (1.11%) | 7 (0.77%) |
| crypto_accel | 2 (0.22%) | 7 (0.77%) |
| shell_e2e | 6 (0.67%) | 1 (0.11%) |
| udp | 4 (0.44%) | 1 (0.11%) |
| unlisted | 0 (0.00%) | 0 (0.00%) |
| user | 1 (0.11%) | 0 (0.00%) |

| Top non-fixture functions in B | A | B |
|---|---:|---:|
| `sha256_avx2` (external) | 110 (12.20%) | 110 (12.17%) |
| `x25519_fe64` (external) | 94 (10.42%) | 98 (10.84%) |
| `ed64_verify_core` (external) | 74 (8.20%) | 74 (8.19%) |
| `ge64_scalarmult_base` (external) | 46 (5.10%) | 41 (4.54%) |
| `keccak_f1600` (external) | 26 (2.88%) | 35 (3.87%) |

#### 10,000 DATAGRAM echoes

A recorded 863 samples, including 7 profiler frames (0.81%).
`pion_prof_on_reserved_add` accounted for 4 (0.46% of all samples).
`pion_prof_on_reserved_sub` accounted for 3 (0.35% of all samples).
`finish_fused_tag` accounted for 0 (0.00% of all samples).

B recorded 848 samples, including 7 profiler frames (0.83%).
`pion_prof_on_reserved_add` accounted for 4 (0.47% of all samples).
`pion_prof_on_reserved_sub` accounted for 3 (0.35% of all samples).
`finish_fused_tag` accounted for 8 (0.94% of all samples).

| Self samples | A | B |
|---|---:|---:|
| kernel / libc / udp bridge | 297 (34.70%) | 296 (35.20%) |
| SHA-256 / HMAC / HKDF (C) | 149 (17.41%) | 160 (19.02%) |
| shell_e2e | 154 (17.99%) | 134 (15.93%) |
| AES-128-GCM + header protection (C) | 83 (9.70%) | 72 (8.56%) |
| quic | 76 (8.88%) | 67 (7.97%) |
| RC inc/dec/destroy (#811) | 55 (6.43%) | 55 (6.54%) |
| other runtime / C | 11 (1.29%) | 23 (2.73%) |
| allocator | 11 (1.29%) | 15 (1.78%) |
| udp | 12 (1.40%) | 9 (1.07%) |
| crypto_accel | 5 (0.58%) | 8 (0.95%) |
| crypto | 0 (0.00%) | 1 (0.12%) |
| tls13 | 0 (0.00%) | 1 (0.12%) |
| unlisted | 0 (0.00%) | 0 (0.00%) |
| user | 3 (0.35%) | 0 (0.00%) |

| Top non-fixture functions in B | A | B |
|---|---:|---:|
| `sha256_avx2` (external) | 148 (17.29%) | 160 (19.02%) |
| `pion_crypto_accel_seal_fused` (external) | 38 (4.44%) | 35 (4.16%) |
| `pion_crypto_accel_open_fused` (external) | 31 (3.62%) | 27 (3.21%) |
| `pion_rc_inc` (runtime_rc) | 19 (2.22%) | 20 (2.38%) |
| `pion_rc_dec` (runtime_rc) | 24 (2.80%) | 17 (2.02%) |

## Historical measurements at `05021080`

The A and B labels below apply to this earlier comparison only.

A is [`8a1fee5f`](https://github.com/AFK-surf/pion-native/commit/8a1fee5ff05ba58f671c9e62f72106e93045d642)
with `pionc` `9ec77195`. B uses `c462ef48` plus `crypto` 0.8.4, `iroh_endpoint` 0.3.3,
`flate` 0.1.6 and `updater` 0.3.6. A/B measures the combined change. Both use the
published Linux x86-64 toolchains and `--release`. Rust is the unchanged twin with
fat LTO. For each workload, run one warm-up and nine measured rounds, alternating
A, B, Rust with Rust, B, A. X means X25519 and PQ means X25519MLKEM768.

Times are medians in milliseconds unless marked otherwise. Each timing ratio cell gives the
ratio of medians (percentage relative to 1), then the median of the nine paired ratios
[min, nearest-rank P95, which is the maximum here]. Above 1 favors the denominator.
A range spanning 1 means the direction varied or tied across rounds. Small movements
and sub-millisecond phases are especially sensitive to scheduling and clock resolution.

- Read the phase clocks for steady state. Rust seeds its TLS RNG from CPU jitter during
  setup. The Pion benchmark uses a deterministic counter. Whole-process times include both.
- Upload includes zstd compression, transfer, decompression and digest verification.
  The reverse transfer is the 256 KiB echo stream. Its clock includes the preceding
  10 MB DATAGRAM digest. The Digest and Echo less digest rows split that clock within each round.
- Storage includes fsync waits, a Tokio runtime start on the Rust netwatch path, and
  different Opus decoders (system libopus vs opus-rs). The PCM hashes can differ.
- The updater probe uses a temporary driver calling the unchanged `updater_roundtrip()`
  100 times per process, checking each line against the expected signed and verified
  result including rejection of a forged envelope. It alternates A and B separately.
  Rust has no counterpart. The probe is excluded from sizes and steady-state results.
- Pion includes the additional protocol checks and dynamically links libzstd. Rust
  statically links its bundled libzstd. Peak RSS is the median per-process peak.
  On Xeon, rustc 1.100.1 and GNU ld 2.42 were installed. The 16 MiB upload produced
  967,499 bytes with system libzstd 1.5.5 and 965,527 with bundled 1.6.0. The relay
  produced 2,010,425 and 2,009,395 bytes respectively.

### Xeon at `05021080`

The stripped build shrank by 20.736 KB (0.95%). For 10,000 DATAGRAM echoes, the
ratio of medians suggests an 8.24% gain over A, but the paired median is 0.999×.
All three builds took 191–220 ms in the first three rounds and 114–136 ms in the
last five. Round four crossed the transition. Rust led B in all nine rounds.
There were no reported QUIC retransmissions. The 200 PQ handshakes also change direction
between the two statistics (Rust/B 0.974× versus 1.022× paired). The echo stream
alone trails Rust. Including the digest puts B ahead. SQLite and cold builds took
longer with B than A, and neither the updater nor the uploads show a consistent gain.

**Intel(R) Xeon(R) CPU @ 2.00GHz** (2 logical CPUs, Linux x86-64). The one-minute load average
was 0.99 before the run and 1.69 after. Across the five steady-state phases, Rust/B ranged from
0.976× to 1.429×. The lowest was DATAGRAM echoes.

| Workload | A | B | Rust | A/B | Rust/B | Rust/A |
|---|---:|---:|---:|---:|---:|---:|
| Upload X wall | 111.0200 | 111.4100 | 198.1300 | 0.9965× (-0.35%) · 0.9957 [0.8421, 1.1006] | 1.7784× (+77.84%) · 1.7772 [1.5706, 1.9097] | 1.7846× (+78.46%) · 1.7883 [1.6103, 1.9160] |
| Upload X cpu | 106.5600 | 106.9400 | 196.9700 | 0.9964× (-0.36%) · 0.9964 [0.8675, 1.0805] | 1.8419× (+84.19%) · 1.8376 [1.6747, 1.9772] | 1.8484× (+84.84%) · 1.8468 [1.6973, 1.9646] |
| Upload X setup | 4.4020 | 4.2350 | 52.7040 | 1.0394× (+3.94%) · 1.0189 [0.9901, 1.1248] | 12.4449× (+1144.49%) · 12.6574 [10.8952, 13.3468] | 11.9727× (+1097.27%) · 12.0457 [10.7700, 12.9320] |
| Upload X handshake | 0.8010 | 0.8330 | 0.9610 | 0.9616× (-3.84%) · 0.9840 [0.6634, 1.0840] | 1.1537× (+15.37%) · 1.1621 [1.0086, 1.5716] | 1.1998× (+19.98%) · 1.2152 [1.0679, 1.5429] |
| Upload X upload | 101.7540 | 102.4440 | 140.9720 | 0.9933× (-0.67%) · 0.9980 [0.8342, 1.1047] | 1.3761× (+37.61%) · 1.3728 [1.1924, 1.5083] | 1.3854× (+38.54%) · 1.3801 [1.2426, 1.5185] |
| Upload PQ wall | 112.1500 | 111.5100 | 197.0200 | 1.0057× (+0.57%) · 0.9912 [0.8874, 1.0984] | 1.7668× (+76.68%) · 1.7585 [1.5964, 1.8500] | 1.7568× (+75.68%) · 1.7645 [1.5327, 1.9477] |
| Upload PQ cpu | 106.7200 | 107.1100 | 195.5900 | 0.9964× (-0.36%) · 0.9911 [0.9057, 1.0661] | 1.8261× (+82.61%) · 1.8199 [1.6883, 1.9283] | 1.8327× (+83.27%) · 1.8361 [1.6323, 2.0152] |
| Upload PQ setup | 4.3750 | 4.1920 | 51.8640 | 1.0437× (+4.37%) · 1.0347 [0.8960, 1.0692] | 12.3721× (+1137.21%) · 12.2514 [10.6731, 13.1148] | 11.8546× (+1085.46%) · 11.9118 [11.0966, 13.3406] |
| Upload PQ handshake | 1.0480 | 1.0910 | 1.2170 | 0.9606× (-3.94%) · 0.9757 [0.8544, 1.0790] | 1.1155× (+11.55%) · 1.1171 [1.0500, 1.2254] | 1.1613× (+16.13%) · 1.1613 [0.9813, 1.3797] |
| Upload PQ upload | 102.8290 | 102.0550 | 140.4390 | 1.0076× (+0.76%) · 0.9890 [0.8840, 1.1144] | 1.3761× (+37.61%) · 1.3512 [1.2373, 1.4566] | 1.3658× (+36.58%) · 1.3678 [1.1772, 1.5376] |
| Migration wall | 183.9100 | 180.2800 | 243.3500 | 1.0201× (+2.01%) · 1.0047 [0.9220, 1.5431] | 1.3498× (+34.98%) · 1.3803 [1.3002, 1.4241] | 1.3232× (+32.32%) · 1.3604 [0.8426, 1.4448] |
| Migration cpu | 180.1700 | 179.0500 | 241.9100 | 1.0063× (+0.63%) · 0.9910 [0.9229, 1.4643] | 1.3511× (+35.11%) · 1.3645 [1.3014, 1.4273] | 1.3427× (+34.27%) · 1.3855 [0.8888, 1.4478] |
| Migration setup | 0.2640 | 0.2580 | 52.1590 | 1.0233× (+2.33%) · 0.9714 [0.7946, 1.3056] | 202.1667× (+20116.67%) · 240.0701 [196.0865, 306.0811] | 197.5720× (+19657.20%) · 234.9505 [188.0284, 307.1186] |
| Migration handshake | 0.8370 | 0.8810 | 1.0480 | 0.9501× (-4.99%) · 1.0906 [0.8297, 2.3139] | 1.1896× (+18.96%) · 1.2413 [1.0681, 1.7084] | 1.2521× (+25.21%) · 1.2521 [0.4616, 1.5664] |
| Migration dgram | 134.7010 | 124.4470 | 121.4200 | 1.0824× (+8.24%) · 0.9990 [0.8826, 1.8150] | 0.9757× (-2.43%) · 0.9269 [0.8842, 0.9958] | 0.9014× (-9.86%) · 0.9458 [0.5000, 1.0427] |
| Migration echo | 46.5530 | 46.8830 | 67.0170 | 0.9930× (-0.70%) · 0.9925 [0.9159, 1.1634] | 1.4295× (+42.95%) · 1.5182 [1.2555, 1.7220] | 1.4396× (+43.96%) · 1.4496 [1.3545, 1.8338] |
| Digest | 40.9340 | 41.3560 | 61.5770 | 0.9898× (-1.02%) · 1.0031 [0.9125, 1.0653] | 1.4889× (+48.89%) · 1.5659 [1.3114, 1.8656] | 1.5043× (+50.43%) · 1.5102 [1.4051, 1.9699] |
| Echo less digest | 5.2950 | 5.6250 | 5.3740 | 0.9413× (-5.87%) · 0.9419 [0.8872, 1.8206] | 0.9554× (-4.46%) · 0.9004 [0.8059, 1.1293] | 1.0149× (+1.49%) · 0.9677 [0.4946, 1.0732] |
| 200 X wall | 136.4100 | 134.0900 | 193.2900 | 1.0173× (+1.73%) · 1.0244 [0.9089, 1.0903] | 1.4415× (+44.15%) · 1.4417 [1.2722, 1.4840] | 1.4170× (+41.70%) · 1.4054 [1.3223, 1.4396] |
| 200 X cpu | 135.2000 | 132.9700 | 192.1400 | 1.0168× (+1.68%) · 1.0256 [0.9165, 1.0887] | 1.4450× (+44.50%) · 1.4461 [1.2857, 1.4871] | 1.4212× (+42.12%) · 1.4082 [1.3282, 1.4428] |
| 200 X setup | 0.0540 | 0.0580 | 49.5180 | 0.9310× (-6.90%) · 0.9310 [0.6957, 1.8519] | 853.7586× (+85275.86%) · 835.5517 [704.0580, 979.4444] | 917.0000× (+91600.00%) · 917.0000 [528.9000, 1127.0233] |
| 200 X handshakes | 116.6990 | 115.2100 | 126.5940 | 1.0129× (+1.29%) · 1.0301 [0.9034, 1.0899] | 1.0988× (+9.88%) · 1.0923 [0.9635, 1.1655] | 1.0848× (+8.48%) · 1.0721 [0.9882, 1.1240] |
| 200 PQ wall | 196.3800 | 200.0200 | 241.8300 | 0.9818× (-1.82%) · 1.0040 [0.8810, 1.0784] | 1.2090× (+20.90%) · 1.2584 [1.2090, 1.3887] | 1.2314× (+23.14%) · 1.2657 [1.2150, 1.3907] |
| 200 PQ cpu | 195.1000 | 198.1500 | 240.7000 | 0.9846× (-1.54%) · 1.0044 [0.9843, 1.0657] | 1.2147× (+21.47%) · 1.2727 [1.2125, 1.4109] | 1.2337× (+23.37%) · 1.2510 [1.2086, 1.3860] |
| 200 PQ setup | 0.0570 | 0.0720 | 50.6220 | 0.7917× (-20.83%) · 0.9286 [0.5000, 1.1020] | 703.0833× (+70208.33%) · 885.3750 [604.9877, 1249.4583] | 888.1053× (+88710.53%) · 953.4808 [676.1806, 1389.5082] |
| 200 PQ handshakes | 174.0200 | 176.9190 | 172.2390 | 0.9836× (-1.64%) · 1.0111 [0.8858, 1.0825] | 0.9735× (-2.65%) · 1.0221 [0.9197, 1.1108] | 0.9898× (-1.02%) · 1.0159 [0.9096, 1.1099] |
| Relay wall | 209.2800 | 205.5000 | 283.9100 | 1.0184× (+1.84%) · 1.0102 [0.9324, 1.0972] | 1.3816× (+38.16%) · 1.3625 [1.2630, 1.4830] | 1.3566× (+35.66%) · 1.3487 [1.2599, 1.4457] |
| Relay cpu | 208.1000 | 204.2400 | 282.5700 | 1.0189× (+1.89%) · 1.0102 [0.9357, 1.0856] | 1.3835× (+38.35%) · 1.3639 [1.2645, 1.4855] | 1.3579× (+35.79%) · 1.3501 [1.2744, 1.4476] |
| Relay setup | 4.1970 | 4.1170 | 2.0730 | 1.0194× (+1.94%) · 1.0315 [0.9538, 1.5594] | 0.5035× (-49.65%) · 0.5095 [0.4473, 0.5443] | 0.4939× (-50.61%) · 0.4911 [0.3336, 0.5239] |
| Relay handshake | 0.0760 | 0.0730 | 0.0950 | 1.0411× (+4.11%) · 1.0000 [0.6356, 1.5797] | 1.3014× (+30.14%) · 1.1014 [0.9011, 1.7681] | 1.2500× (+25.00%) · 1.2963 [0.6972, 1.6053] |
| Relay relay | 201.2710 | 197.4670 | 278.5840 | 1.0193× (+1.93%) · 1.0117 [0.9287, 1.0892] | 1.4108× (+41.08%) · 1.3930 [1.2864, 1.5176] | 1.3841× (+38.41%) · 1.3770 [1.2958, 1.4789] |
| Storage wall | 408.3000 | 407.0100 | 442.2600 | 1.0032× (+0.32%) · 0.9974 [0.9786, 1.2230] | 1.0866× (+8.66%) · 1.0821 [1.0147, 1.1703] | 1.0832× (+8.32%) · 1.0832 [0.8297, 1.1622] |
| Storage cpu | 89.4600 | 91.2100 | 124.4200 | 0.9808× (-1.92%) · 0.9974 [0.9073, 1.3480] | 1.3641× (+36.41%) · 1.3710 [1.2343, 1.5907] | 1.3908× (+39.08%) · 1.3746 [0.9814, 1.6043] |
| Storage net | 0.1661 | 0.1452 | 1.6498 | 1.1442× (+14.42%) · 1.0358 [0.9417, 1.4595] | 11.3627× (+1036.27%) · 11.2205 [9.9746, 23.0710] | 9.9306× (+893.06%) · 10.1245 [8.4618, 23.6300] |
| Storage fs | 340.9873 | 338.9723 | 351.4186 | 1.0059× (+0.59%) · 1.0059 [0.9534, 1.1728] | 1.0367× (+3.67%) · 1.0371 [0.9426, 1.0886] | 1.0306× (+3.06%) · 1.0194 [0.8037, 1.0823] |
| Storage sqlite | 28.1051 | 28.7779 | 29.0303 | 0.9766× (-2.34%) · 0.9683 [0.9010, 1.4798] | 1.0088× (+0.88%) · 1.0055 [0.9061, 1.1014] | 1.0329× (+3.29%) · 1.0383 [0.7222, 1.1157] |
| Storage opus | 35.8364 | 34.7741 | 59.4048 | 1.0305× (+3.05%) · 1.0034 [0.9852, 1.5517] | 1.7083× (+70.83%) · 1.7284 [1.6272, 2.1277] | 1.6577× (+65.77%) · 1.6883 [1.1139, 2.1259] |
| Cold build (s) | 19.0800 | 19.4200 | — | 0.9825× (-1.75%) · 0.9454 [0.8765, 1.0496] | — | — |
| 100 updater calls (probe) | 133.0179 | 131.5102 | — | 1.0115× (+1.15%) · 0.9943 [0.9459, 1.1638] | — | — |

| Workload | A | B | Rust | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| Executable before stripping | 2.609 MB | 2.583 MB | 8.111 MB | 1.010× (+1.0%) | 3.140× (+214.0%) |
| Stripped executable | 2.184 MB | 2.163 MB | 7.488 MB | 1.010× (+1.0%) | 3.462× (+246.2%) |
| Upload X peak RSS | 10.760 MB | 11.665 MB | 12.452 MB | 0.922× (-7.8%) | 1.067× (+6.7%) |
| Upload PQ peak RSS | 10.891 MB | 11.928 MB | 12.714 MB | 0.913× (-8.7%) | 1.066× (+6.6%) |
| Migration peak RSS | 6.029 MB | 6.029 MB | 7.733 MB | 1.000× (+0.0%) | 1.283× (+28.3%) |
| 200 X peak RSS | 5.243 MB | 5.112 MB | 7.209 MB | 1.026× (+2.6%) | 1.410× (+41.0%) |
| 200 PQ peak RSS | 5.112 MB | 5.112 MB | 7.340 MB | 1.000× (+0.0%) | 1.436× (+43.6%) |
| Relay peak RSS | 10.797 MB | 12.059 MB | 10.748 MB | 0.895× (-10.5%) | 0.891× (-10.9%) |
| Storage peak RSS | 7.815 MB | 9.093 MB | 8.913 MB | 0.859× (-14.1%) | 0.980× (-2.0%) |

One Rust build with a fresh target directory took 279.75 s. No paired Rust build ratio is available. The Pion cold-build row
uses an empty compiler cache each time with Git dependencies already present, alternating
A/B and B/A after one discarded pair. Sizes use decimal MB. The stripped binary changed by
-20.736 KB (-0.95%) from A to B.

The two handshake batches, storage, relay and protocols each shed 53 heap objects, 5,824 heap bytes, 108 payload allocations and 40 RC operations per process. The fixed difference across different commands is consistent with shared startup work. It does not establish a per-handshake saving.

### Allocation and reference counts on Xeon

One separate `--profile=alloc,rc` run per build and command. A → B, percent change in counts or bytes. The last row subtracts the zero-DATAGRAM run and divides by 10,000, with no echo stream.

| Command | Heap objects | Heap bytes | Payload allocations | RC operations |
| --- | ---: | ---: | ---: | ---: |
| stream-x25519 | 108,058 → 108,002 (-0.05%) | 6,375,696 → 6,369,800 (-0.09%) | 3,098 → 2,976 (-3.94%) | 234,017 → 233,972 (-0.02%) |
| stream-x25519mlkem768 | 107,910 → 107,958 (+0.04%) | 6,364,224 → 6,364,504 (+0.00%) | 3,052 → 3,007 (-1.47%) | 231,505 → 232,662 (+0.50%) |
| Migration | 219,719 → 219,708 (-0.01%) | 12,639,120 → 12,636,144 (-0.02%) | 97,295 → 97,215 (-0.08%) | 2,613,878 → 2,614,244 (+0.01%) |
| x25519 | 396,994 → 396,941 (-0.01%) | 30,709,528 → 30,703,704 (-0.02%) | 15,196 → 15,088 (-0.71%) | 1,206,587 → 1,206,547 (-0.00%) |
| x25519mlkem768 | 415,194 → 415,141 (-0.01%) | 31,320,736 → 31,314,912 (-0.02%) | 26,996 → 26,888 (-0.40%) | 1,278,787 → 1,278,747 (-0.00%) |
| relay | 147,002 → 146,949 (-0.04%) | 8,163,920 → 8,158,096 (-0.07%) | 22,218 → 22,110 (-0.49%) | 212,681 → 212,641 (-0.02%) |
| Storage | 103,936 → 103,883 (-0.05%) | 5,920,480 → 5,914,656 (-0.10%) | 334 → 226 (-32.34%) | 163,947 → 163,907 (-0.02%) |
| Protocols | 55,186 → 55,133 (-0.10%) | 5,944,936 → 5,939,112 (-0.10%) | 3,719 → 3,611 (-2.90%) | 328,885 → 328,845 (-0.01%) |
| Per DATAGRAM | 20.87 → 20.872 (+0.01%) | 1,175.063 → 1,175.239 (+0.01%) | 9.545 → 9.546 (+0.02%) | 251.73 → 251.788 (+0.02%) |

The latest AMD EPYC results remain those of `4d56f1dd`. No EPYC instance was available for this run.

## Historical measurements at `8a1fee5f`

The following analysis through “Summary” uses the labels, compilers and hosts of
`8a1fee5f`. “This revision” in this section refers to that snapshot. Its A/B/C
labels are local to that experiment. The earlier EPYC data is from `4d56f1dd`.

Linux x86_64: an idle cloud VM (a reused instance, not a freshly booted one: up 9 minutes when the
measurement script started and 15 minutes when the measured rounds started), Intel Xeon @ 2.20 GHz
(12 CPUs; AVX2, BMI2, ADX and AVX-512, **no SHA extensions and no VAES**), kernel 6.6, Ubuntu
24.04 (system libzstd 1.5.5). Idleness is checked only by the 1-minute load average before the
measured rounds (0.98; the 5- and 15-minute averages were still 3.31 and 2.60 from the builds;
1.77 / 3.09 / 2.57 after; `bench_compare.py --max-load 1.0`, as `run_bench.sh` with
`MAX_LOAD=1.0` passes it, refuses to start at or above 1.0) and evened out by the alternating
rounds. `pionc` at `AFK-surf/pion@9ec77195` and `@d989effa` (`--release`; both the published
`linux-x86_64` toolchains of those commits, used as shipped, not rebuilt on the VM), `quic` 0.3.9,
`tls13` 0.6.6, `crypto_accel` 0.1.13, `iroh_endpoint` 0.3.2 and `udp` 0.1.1, the Rust twin with
rustc 1.100.1 `--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system
libzstd and decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and
`opus-rs`. 1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is
byte-identical across the implementations (SHA-256 checked on every run). Ratios are Rust time
(or size) divided by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust
is.

The same rounds measured four implementations, built on the same VM, to separate what the new
packages change from what the new compiler changes:

- **A**: `4d56f1dd`, the previous state of this directory (`quic` 0.3.8, `crypto_accel` 0.1.12),
  built by `pionc` `d989effa`;
- **B**: this revision's sources (`quic` 0.3.9, `crypto_accel` 0.1.13), built by the previous
  compiler, `pionc` `d989effa`;
- **C**: this revision (the same sources) built by `pionc` `9ec77195`, the "Pion" columns below;
- **Rust**: the twin (unchanged).

A → B is what the packages change, B → C what the compiler changes (`9ec77195` includes
[AFK-surf/pion#867](https://github.com/AFK-surf/pion/pull/867) and #868), A → C the whole
revision. The ratios of the phases tabled in
[A/B/C](#abc-quic-039-crypto_accel-0113-and-pionc-9ec77195) (single handshakes, steady-state
phases, the 200 handshakes and the storage steps) are given two ways there: as the ratio of the
medians and as the median (with min and P95) of the 9 per-round ratios (A, B, C and Rust alternate
within a round). The whole-process, `setup`, relay handshake and `netwatch` ratios are given as
ratios of medians only (their paired values are in the evidence's `calc.txt`). **The second VM
type (AMD EPYC with SHA extensions and VAES) was not re-run at this revision** (no such VM could be
started); [A second host](#a-second-host-amd-epyc-with-sha-ni-and-vaes) keeps the previous
revision's measurement, labelled as such, and nothing in it is a measurement of this revision.
Different VMs of one type put the same Pion phase a few percent apart (A here reproduces the
previous revision's measurement of the same build at 128.50 against 128.41 ms for the 10,000
DATAGRAM echoes and 118.06 against 117.28 ms for 200 X25519 handshakes), so compare the columns of
one run, not figures across revisions.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 113.9 ms | 202.9 ms | 1.78x | 109.3 ms | 201.8 ms | 1.85x | 10.3 MiB | 11.9 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 113.8 ms | 203.3 ms | 1.79x | 109.5 ms | 202.1 ms | 1.85x | 10.4 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 178.3 ms | 242.2 ms | 1.36x | 177.2 ms | 241.0 ms | 1.36x | 5.8 MiB | 7.5 MiB |
| QUIC 200 full handshakes, X25519 | 132.9 ms | 188.4 ms | 1.42x | 131.9 ms | 187.3 ms | 1.42x | 4.9 MiB | 6.9 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 177.3 ms | 227.0 ms | 1.28x | 176.2 ms | 225.9 ms | 1.28x | 4.9 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 214.6 ms | 291.8 ms | 1.36x | 213.4 ms | 290.7 ms | 1.36x | 10.3 MiB | 10.5 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 421.4 ms | 453.5 ms | 1.08x | 89.1 ms | 122.7 ms | 1.38x | 7.5 MiB | 8.4 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,280 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on all seven workloads (by 0.20 MiB on the
relay pipeline). A's whole-process wall times were 113.8, 113.5, 180.1, 137.5, 181.8, 213.2 and
420.3 ms and B's 114.3, 114.3, 188.6, 133.9, 180.0, 215.4 and 416.6 ms (same order); A's and B's
peak RSS were within 0.13 MiB of C's.

The DATAGRAM process's wall time exceeds its CPU time by 1.1–1.2 ms in A, B, C and Rust alike
(1.13 / 1.18 / 1.11 / 1.20 ms); the uploads use 4.2–5.0 ms less CPU than wall time in A, B and C
(Rust: 1.1–1.2 ms), as in the previous revisions (see
[the NAT rebinding](#the-nat-rebinding-no-longer-idles)).

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion C (`quic` 0.3.9, `crypto_accel` 0.1.13, `pionc` `9ec77195`) | 2,601,224 B (2.48 MiB) | **2,175,744 B (2.07 MiB)** |
| Pion B (same sources, `pionc` `d989effa`) | 2,603,992 B (2.48 MiB) | 2,178,512 B (2.08 MiB) |
| Pion A (`4d56f1dd`) | 2,565,232 B (2.45 MiB) | 2,139,920 B (2.04 MiB) |
| Rust `--release`, fat LTO | 8,111,320 B (7.74 MiB) | 7,488,224 B (7.14 MiB) |

A → B adds 38,592 B after `strip` (the same 38,592 B of `text`: the two package versions), B → C
removes 2,768 B (`text`), so A → C is +35,824 B (+1.7%).

Building this revision's `pion/` from an empty CAS (`pionc build --release`, git dependencies
already fetched, the two compilers alternating, 3 builds each, 12 CPUs) took 4.30 s (wall, median;
4.13–4.36 s) with `d989effa` and 4.22 s (4.18–4.40 s) with `9ec77195`, 27.8 s of CPU time each
(medians) and 148 MiB of peak RSS each: the compiler change does not move the cold build.

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.2–53.6 ms on this host (the rest is the sockets, the TLS configurations, the server
endpoint and the corpus). The Pion side has no such cost **because this benchmark gives it a
deterministic counter as its entropy source** (so runs are reproducible), not because it seeds a
CSPRNG faster: its whole `setup` is 0.06–4.51 ms. That one-time 51 ms is also why 200 X25519MLKEM768
handshakes come out at 1.28x for the whole process while the handshakes themselves run at 1.01x.
Read the phases below for the steady state.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to `HandshakeConfirmed`
(for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state. Every phase listed
is required in every run (`bench_compare.py` aborts otherwise), and the report lists, for the
`quic-stream` and `quic-dgram` workloads, the largest number of datagrams any measured round
resent (0 for every implementation in each of them here; `quic-hs` does not report it).

Both sides close a phase with the time read when the event that ends it arrived. In `quic-dgram`
that is the last echo, so the SHA-256 over all 10,000 patterns that follows it (10 MB, the
`datagrams ... sha256=` line) is timed in the **256 KiB echo stream** phase on both sides, not in
the DATAGRAM phase; likewise the PCM SHA-256 is timed in the `opus` step. Both programs also
report that digest's own time as `digest_us` (a part of `echo_us`, read around the digest loop;
not a phase of its own): [the echo phase split](#the-echo-phase-split-digest-and-stream).

| workload | phase | Pion (C) | Rust | Pion vs Rust | A (`4d56f1dd`) | B (new packages, `d989effa`) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | setup | 4.51 ms | 53.56 ms | 11.86x | 4.57 ms | 4.57 ms |
|  | handshake | 0.79 ms | 1.05 ms | 1.33x | 0.81 ms | 0.79 ms |
|  | 16 MiB upload | 104.52 ms | 145.17 ms | **1.39x** | 104.50 ms (1.39x) | 104.77 ms (1.39x) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | setup | 4.49 ms | 53.64 ms | 11.95x | 4.38 ms | 4.54 ms |
|  | handshake | 1.07 ms | 1.30 ms | 1.22x | 1.06 ms | 1.05 ms |
|  | 16 MiB upload | 104.43 ms | 145.05 ms | **1.39x** | 104.47 ms (1.39x) | 105.13 ms (1.38x) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | setup | 0.24 ms | 51.23 ms | — | 0.24 ms | 0.24 ms |
|  | handshake | 0.79 ms | 1.05 ms | 1.33x | 0.81 ms | 0.79 ms |
|  | 10,000 DATAGRAM echoes | 126.42 ms | 119.15 ms | **0.94x** | 128.50 ms (0.93x) | 136.48 ms (0.87x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 46.79 ms | 66.72 ms | **1.43x** | 46.73 ms (1.43x) | 47.10 ms (1.42x) |
| QUIC 200 full handshakes, X25519 | setup | 0.06 ms | 51.25 ms | — | 0.06 ms | 0.06 ms |
|  | 200 handshakes | 114.02 ms | 120.80 ms | **1.06x** | 118.06 ms (1.02x) | 114.23 ms (1.06x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.06 ms | 51.34 ms | — | 0.06 ms | 0.06 ms |
|  | 200 handshakes | 156.88 ms | 158.09 ms | **1.01x** | 161.08 ms (0.98x) | 158.88 ms (0.99x) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | setup | 4.35 ms | 2.15 ms | 0.49x | 4.41 ms | 4.45 ms |
|  | handshake | 0.08 ms | 0.08 ms | 1.01x | 0.07 ms | 0.08 ms |
|  | 2,048 relay messages (32 MiB) | 206.35 ms | 286.51 ms | **1.39x** | 204.92 ms (1.40x) | 207.10 ms (1.38x) |
| storage + media (netwatch, fs_ops, sqlite, opus) | netwatch | 0.15 ms | 1.48 ms | 9.55x | 0.15 ms | 0.15 ms |
|  | fs_ops | 354.45 ms | 355.82 ms | 1.00x | 352.63 ms | 348.65 ms |
|  | sqlite | 29.20 ms | 30.39 ms | 1.04x | 28.53 ms | 28.93 ms |
|  | opus (404 packets, + the PCM digest) | 35.56 ms | 59.31 ms | 1.67x | 35.44 ms | 35.58 ms |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.94x (QUIC
10,000 DATAGRAM echoes: 0.943x of medians, 0.950x as the median of the 9 paired per-round ratios,
which range from 0.876x to 0.996x, so Rust is ahead in every round); all 5 steady-state phases
0.94x–1.43x (A: 0.93x–1.43x; B: 0.87x–1.42x). **The DATAGRAM phase is still below 0.95x on this
host by the ratio of medians.** The `quic-hs` handshakes are not steady state and stay out of this
line, as the single handshakes do. `bench_compare.py` prints one such line for every
implementation other than the baseline.

**200 sequential handshakes are faster in Pion than in Rust with both groups on this host: 114.02
against 120.80 ms with X25519 (1.06x; paired 1.060x, min 1.047x) and 156.88 against 158.09 ms with
X25519MLKEM768 (1.01x; paired 1.008x, min 0.984x, so Rust is ahead in some rounds)**, from 1.02x
and 0.98x in A. One handshake in a fresh process takes 0.79 ms (Pion) against 1.05 ms (Rust) with
X25519 and 1.07 ms against 1.30 ms with X25519MLKEM768. In `quic-hs`, with warm caches and the TLS
configurations built once, one handshake takes 0.57 ms against 0.60 ms (X25519) and 0.78 ms
against 0.79 ms (X25519MLKEM768).

What the running transcript hash (`tls13` 0.6.5) changed at Wave 8, against Wave 7, both on the
same kind of VM with `974cc451`:

| `quic-hs`, 200 handshakes (medians) | Wave 7 (`tls13` 0.6.4) | Wave 8 (`tls13` 0.6.5) | change | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: |
| X25519 | 161.93 ms (0.81 ms each) | 155.80 ms (0.78 ms each) | −3.8% | 0.74x → 0.77x |
| X25519MLKEM768 | 236.35 ms (1.18 ms each) | 208.59 ms (1.04 ms each) | −11.7% | 0.66x → 0.75x |

The Rust side was unchanged (120.52 → 120.07 ms and 156.03 → 155.93 ms). The X25519MLKEM768 gain
(−27.8 ms over 200 handshakes, 0.14 ms per handshake) is larger than the 7% run-to-run spread
and follows the transcript: its ClientHello and ServerHello carry 2.3 KB more key share, which
`tls13` 0.6.4 hashed again four to five times per side and 0.6.5 hashes once. The X25519 gain
(−3.8%) is the size of the spread and is not claimed on its own.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 89.1 ms (Pion) and
  122.7 ms (Rust) of CPU against 421.4 ms and 453.5 ms of wall time, and both sides make the same
  system calls. Read 1.00x as disk latency, not code speed; the same disk wait puts A, B and C up
  to 1.7% apart on this host (B → C +1.7%, A → C +0.5%), with per-round A / C ratios from 0.932 to
  1.052.
- `netwatch` 9.55x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.67x compares two different decoders: the system C `libopus` on the Pion side against
  the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on stderr
  and not compared). It measures the libraries, not the languages; the step also hashes the PCM,
  which is why `crypto_accel` 0.1.10 made it 17% faster on this host.
- `sqlite` 1.04x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

### Where the Pion time goes (function-level attribution)

The tables of this section were measured five pins ago (`2055c1b7` → `ffc7c258`, with `quic`
0.3.3, `udp` 0.1.0 and `crypto_accel` 0.1.7); the same counts for A, B and C of this revision are
in [A/B/C](#abc-quic-039-crypto_accel-0113-and-pionc-9ec77195). Later revisions took them from
57.78 to 47.95 (`c8656519`, `udp` 0.1.1, `quic` 0.3.4), 41.11 (`254cd5c2`, `quic` 0.3.5), 38.98
(`c4545f3d`, `quic` 0.3.6), 27.83 (`d989effa` with `quic` 0.3.7), 27.83 (`4d56f1dd`, `quic` 0.3.8:
this revision's A, which reproduces that count) and 20.87 heap objects per echo (this revision, B
and C alike), and from 454.2 to 412.3, 305.9, 308.0, 292.7, 288.6 and 251.7 RC operations.

`pionc run --release --profile=...` on the same VM as the tables above, same packages, once with
each compiler (`2055c1b7` → `ffc7c258`; the `2055c1b7` allocation and RC counts are exactly those
of the previous revision of this page). `profile_attr.py` (this directory) turns the reports into
the tables below:

- **Allocation and RC counts are exact and per unit.** Two `--profile=alloc,rc` runs of the same
  command differ only in the number of units (`quic-dgram x25519 0 -1 0` against
  `quic-dgram x25519 10000 5000 0`; `quic-hs <group> 0` against `quic-hs <group> 200`); their
  difference divided by the units removes the process start, the TLS configurations and (for the
  DATAGRAM echoes) the handshake. The totals cover every allocation and RC operation. The
  per-package and per-function figures cover only what the profiler attributes to one of the
  functions it lists (at most 200, each counted at its first Pion frame); the rest is given as a
  separate figure, never dropped.
- **CPU shares come from a separate `--profile=cpu` run** (`quic-dgram x25519 100000 50000 0`,
  `quic-hs <group> 3000`, 2,624–3,708 samples at 1 ms), because `--profile=rc` compiles RC
  operations out of line. The denominator is every sample of the process minus the profiler's own
  frames (`pion_prof_*`, 7–11% of the samples); samples of functions outside the listed 200 are a
  row of their own. The classes are `profile_attr.py`'s. They are shares of the Pion process's
  CPU, not a comparison with Rust, and are not converted into milliseconds.
- The reports asked for in `--profile=cpu,alloc,rc` form are reproduced with
  `pionc run --release --profile=cpu,alloc,rc --profile-out p.json bench/shell_e2e/pion -- quic-dgram x25519 10000 5000 262144`
  and `... -- quic-hs x25519 200`.

```sh
cd bench/shell_e2e/pion
pionc run --release --profile=alloc,rc --profile-out d0.json . -- quic-dgram x25519 0 -1 0
pionc run --release --profile=alloc,rc --profile-out d.json  . -- quic-dgram x25519 10000 5000 0
pionc run --release --profile=cpu      --profile-out dc.json . -- quic-dgram x25519 100000 50000 0
python3 ../profile_attr.py --base d0.json --run d.json --units 10000 --unit "DATAGRAM echo" --cpu dc.json
```

### Per DATAGRAM echo (one 1000-byte DATAGRAM client → server → client, both ends in the process)

| measure | `2055c1b7` | `ffc7c258` | change |
| --- | ---: | ---: | ---: |
| managed heap objects | 57.83 (3,214 B) | 57.78 (3,212 B) | −0.1% |
| payload (backing) allocations | 17.08 | 17.08 | 0 |
| RC operations | 535.74 (239.0 inc + 296.8 dec) | 454.20 (198.2 inc + 256.0 dec) | **−15.2%** |
| … attributed to listed functions / outside them | 308.14 / 227.60 | 243.18 / 211.02 | |
| `QuicConnection::make_packet` RC operations | 111.77 | 63.19 | **−43.5%** |
| boxed scalar tuples (`alloc:scalar_tuple`) | 2.04 | 2.00 | −2% |
| boxed `Option` (`alloc:option`) | 0.17 | 0.17 | 0 |

With both compilers, less than 0.01 heap objects per echo fall outside the listed functions.

| package (listed functions only, `ffc7c258`) | heap objects | RC ops |
| --- | ---: | ---: |
| `quic` | 27.64 (was 27.68) | 188.87 (was 253.83) |
| `shell_e2e` (this benchmark's driver) | 17.14 | 48.31 |
| `udp` (this repository) | 13.00 | 6.00 |
| outside the listed functions | <0.01 | 211.02 (was 227.60) |

Top functions (`ffc7c258`): heap objects — `drain` (driver) 8.09, `udp::RecvBuffers::meta`
8.00, `QuicConnection::send_datagram` 6.00, `decode_data_frame_into` 4.00 (all unchanged); RC
operations — `QuicConnection::make_packet` 63.19 (was 111.77), `receive_on` 20.01 (24.01),
`detect_loss` 19.31 (19.50), `drain` 16.00 (16.00), `ServerSide::turn` 15.09 (15.09),
`seal_packet` 12.25 (16.25), `PacketKeys::header_aad` 12.00 (12.00), `PacketSpace::take`
11.06 (11.00).

| CPU class (Pion process, `quic-dgram`) | `2055c1b7` | `ffc7c258` |
| --- | ---: | ---: |
| kernel / libc / `udp` bridge (`sendmsg` / `recvmmsg`, unresolved `[external]`) | 28.3% | 25.0% |
| SHA-256 / HMAC / HKDF (C; `compress` alone 23.0% and 24.0%) | 23.1% | 24.0% |
| benchmark driver Pion code (socket drain and send loops, `pattern`, `ClientSide::on_datagram`, ...) | 15.9% | 14.4% |
| AES-128-GCM + header protection (C) | 10.3% | 11.6% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 10.1% | 10.4% |
| `quic` Pion code | 6.9% | 8.0% |
| allocator | 2.8% | 3.6% |
| other (runtime, `udp` / `crypto_accel` / `crypto` Pion code) | 2.6% | 2.9% |
| outside the listed functions | 0.0% | 0.0% |

The CPU runs counted 2,680 (`2055c1b7`) and 2,624 (`ffc7c258`) samples for 100,000 echoes
(266 and 288 of them the profiler's; 2,712 ms and 2,655 ms of wall time, profiler included).

Reading it:

- **Part of the Pion CPU in this phase is the benchmark's own work, not `quic`.** Each echo is
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and after
  the last echo the client takes a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run).
  The Rust twin does the same work; both sides time that digest in the echo-stream phase (see
  "Phase by phase"), but the CPU profile covers it. The SHA-256 row is almost all that digest: `compress` is
  `crypto_accel`'s portable C block function (its SHA-NI kernel never shows up, so this CPU has no
  SHA extensions; the Rust `sha2` crate also runs its software path here). The driver row holds
  the checking loops together with the driver's own socket receive and send loops (`drain`,
  `send_datagram`), which are I/O work every QUIC user has.
- **RC traffic fell by 82 operations per echo (−15%)**, most of it in `make_packet` (−48.6,
  [AFK-surf/pion#828](https://github.com/AFK-surf/pion/pull/828): no RC on `mut` locals, on
  pinned `mut` fields passed to calls or on `mut` match anchors). The RC share of the CPU stayed
  at about 10% (243 → 244 samples), and the 10,000 echoes got 2.7% faster in the head-to-head
  run. `make_packet` is still the largest RC site (63 per echo, 26% of the attributed RC
  operations). In a profile of the `quic` package's own DATAGRAM benchmark (200,000 datagrams),
  `PacketKeys::mask_ok` (header protection) now shows up among the listed functions with
  4,800,132 RC operations (24 per datagram), while `receive_packet` went from 2,400,101 to
  800,055. With `2055c1b7` `mask_ok` was not among the listed functions, so these profiles do not
  show whether it had no RC operations before or whether they were counted in its caller; whether
  inlining or #828 changed it is for the compiler side to check.
- **Boxed scalar tuples are not gone on this path.** #831 returns `Result` / `Option` of 2–3 word
  tuples through a wide result buffer, and removes almost all of them per handshake (below); the
  2.00 left per echo are one site, `udp::send_impl` (the historical profiler reported line 1046 of
  `udp.pion`; the tuple is `let (sfam, shi, slo) = match t.src_ip { ... }` at
  `udp.pion:1108`, built by a `match` expression into a local, not a returned value).
- `StringBuilder::write_bytes` ([AFK-surf/pion#812](https://github.com/AFK-surf/pion/issues/812))
  takes no samples here: `tls13` already encodes with block copies.

### Per handshake (`quic-hs`: one full QUIC + TLS 1.3 handshake, client and server)

`2055c1b7` → `ffc7c258`, same VM, same packages (`tls13` 0.6.5, `crypto_accel` 0.1.7,
`crypto` 0.8.3):

| measure | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| managed heap objects | 2,828 → 2,720 (197,880 → 193,560 B) | 2,963 → 2,837 (203,016 → 197,976 B) |
| … attributed to listed functions / outside them | 2,821.9 / 6.1 → 2,716.9 / 3.1 | 2,949.9 / 13.1 → 2,826.9 / 10.1 |
| payload (backing) allocations | 208 → 208 | 266 → 266 |
| RC operations | 9,540 → **8,814** (−7.6%) | 10,165 → **9,323** (−8.3%) |
| … attributed to listed functions / outside them | 7,710.3 / 1,829.7 → 7,075.3 / 1,738.7 | 8,133.3 / 2,031.7 → 7,394.3 / 1,928.7 |
| boxed scalar tuples (`alloc:scalar_tuple`, #831) | 118 → **10** (−91.5%) | 138 → **12** (−91.3%) |
| boxed `Result` / `Option` | 26 / 13 → 26 / 13 | 26 / 13 → 26 / 13 |

- The boxed scalar tuples per handshake were almost all `quic::read_varint` (100 per handshake
  with X25519, 116 with X25519MLKEM768); #831 returns them through the wide result buffer. The 10 and 12 left are
  `udp::send_impl`, the same site as on the DATAGRAM path.
- `make_packet` RC operations 548 → 360 (X25519) and 640 → 412 (X25519MLKEM768);
  `parse_client_hello` 165 → 133. Unchanged: `quic::PacketKeys::wipe` 736 and `KeyDirection::wipe`
  234 (zeroing retired keys), the driver's `run_handshakes` 412, `asn1::parse_x509_der_with_limits`
  378, `hkdf_sha256_expand_accel` 336, `decode_header_at` 280, `DerReader::read_sequence` 270.
- Per-package RC operations (X25519, listed functions): `quic` 3,968 → 3,433, `tls13`
  1,467 → 1,367, `asn1` 1,348 and the driver 759 unchanged. Heap objects: `quic` 1,183 → 1,076,
  the other packages unchanged.

| CPU class (Pion process, `quic-hs`) | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| Curve25519: X25519 key share + Ed25519 sign / verify (C) | 37.5% → 38.2% | 31.0% → 30.2% |
| SHA-256 / HMAC / HKDF (C) | 20.8% → 19.7% | 19.1% → 19.5% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 10.7% → 10.0% | 10.6% → **8.7%** |
| kernel / libc / `udp` bridge | 10.2% → 10.3% | 11.3% → 10.4% |
| ML-KEM-768 (C) | — | 9.6% → 9.9% |
| `quic` + `tls13` + `crypto` + `asn1` Pion code | 9.6% → 9.8% | 7.7% → 9.6% |
| allocator | 4.3% → 3.6% | 4.0% → 3.5% |
| other (AES-GCM, runtime, driver, `udp`, `crypto_accel` Pion code) | 5.4% → 6.2% | 4.7% → 5.8% |
| outside the listed functions | 1.4% → 1.9% | 2.1% → 2.4% |

The CPU runs: 2,860 → 2,798 samples for X25519 (215 → 188 profiler samples left out, 38 → 50
outside the listed functions) and 3,708 → 3,645 for X25519MLKEM768 (277 → 261 left out, 72 → 81
outside), 3,000 handshakes each.

Reading it:

- **60–62% of the Pion handshake CPU is C crypto kernels in `crypto_accel`** (Curve25519,
  SHA-256, ML-KEM, AES-GCM); the Rust side's `aws-lc` kernels are assembly. Curve25519 (X25519
  and Ed25519) is the largest row in both groups (38.2% and 30.2%), then SHA-256 / HMAC / HKDF
  for the transcript's single pass and the key schedule (almost all in `crypto_accel`'s portable
  C block function `compress`; this CPU has no SHA extensions). This points at the libraries more
  than at code generation.
- 8% fewer RC operations and 91% fewer boxed scalar tuples per handshake left the 200 handshakes
  within noise in the head-to-head run (−1.0% X25519, −0.1% X25519MLKEM768): RC and allocation
  are 12–14% of this CPU, and the crypto kernels did not change.

### A/B/C: `quic` 0.3.9, `crypto_accel` 0.1.13 and `pionc` 9ec77195

A = `4d56f1dd` (`quic` 0.3.8, `crypto_accel` 0.1.12, `pionc` `d989effa`); B = this revision's
sources with `pionc` `d989effa`; C = this revision (`pionc` `9ec77195`). Measured in the same
alternating rounds as Rust, on the Xeon host only. Neither the driver (`quic_e2e.pion`,
`quic_e2e.rs`) nor any workload changed. The change has two parts:

- **Packages (A → B)**: `quic` 0.3.9 reuses DATAGRAM snapshots and takes reference counting off
  the packet path (`seal_packet`, `send_datagram`, `receive_on`); `crypto_accel` 0.1.13 reads
  radix-2^64 Curve25519 tables on x86-64 with BMI2 + ADX (this host) and inlines the group
  operations into the comb and verification loops (outputs byte-identical to 0.1.12).
- **Compiler (B → C)**: `pionc` `9ec77195` includes
  [AFK-surf/pion#867](https://github.com/AFK-surf/pion/pull/867) (no retain / release around a
  builtin call for a `mut` field nothing can release) and
  [#868](https://github.com/AFK-surf/pion/pull/868) (`PionArray` storage of up to 456 B in the
  same allocation as the array, no `drop_fn` for arrays without RC elements).

Every ratio in the two tables below is given two ways: **of medians** (for example
median(A) / median(B)) and **paired** (the median of the 9 per-round ratios A_r / B_r, with
their min and P95, nearest rank). Above 1.000x: the second implementation is faster. ⚑ marks a
difference of more than 2 percentage points between the two; every one is explained under the
tables.

Packages (A / B) and compiler (B / C):

| phase | A | B | C | A → B | A / B: of medians | A / B: paired median [min, P95] | B → C | B / C: of medians | B / C: paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| one handshake (fresh process), X25519, upload workload | 0.81 ms | 0.79 ms | 0.79 ms | −1.9% | 1.019x | 1.009x [0.992, 1.181] | −0.4% | 1.004x | 1.006x [0.952, 1.066] |
| 16 MiB upload, X25519 | 104.50 ms | 104.77 ms | 104.52 ms | +0.3% | 0.997x | 1.001x [0.979, 1.018] | −0.2% | 1.002x | 0.997x [0.980, 1.017] |
| one handshake (fresh process), X25519MLKEM768, upload workload | 1.06 ms | 1.05 ms | 1.07 ms | −0.8% | 1.009x | 1.013x [0.967, 1.073] | +1.3% | 0.987x | 0.977x [0.959, 1.028] |
| 16 MiB upload, X25519MLKEM768 | 104.47 ms | 105.13 ms | 104.43 ms | +0.6% | 0.994x | 0.991x [0.983, 1.005] | −0.7% | 1.007x | 1.007x [0.995, 1.012] |
| one handshake (fresh process), X25519, DATAGRAM workload | 0.81 ms | 0.79 ms | 0.79 ms | −2.4% | 1.024x | 1.013x [0.965, 1.053] | +0.3% | 0.997x | 1.005x [0.950, 1.061] |
| 10,000 DATAGRAM echoes | 128.50 ms | 136.48 ms | 126.42 ms | +6.2% | 0.942x | 0.942x [0.920, 0.957] | −7.4% | 1.080x | 1.076x [1.033, 1.110] |
| 256 KiB echo stream (+ the 10 MB digest) | 46.73 ms | 47.10 ms | 46.79 ms | +0.8% | 0.992x | 0.992x [0.973, 1.001] | −0.7% | 1.007x | 1.004x [0.975, 1.010] |
| 200 handshakes, X25519 | 118.06 ms | 114.23 ms | 114.02 ms | −3.2% | 1.034x | 1.031x [1.009, 1.044] | −0.2% | 1.002x | 1.004x [0.988, 1.026] |
| 200 handshakes, X25519MLKEM768 | 161.08 ms | 158.88 ms | 156.88 ms | −1.4% | 1.014x | 1.015x [0.997, 1.035] | −1.3% | 1.013x | 1.009x [0.995, 1.023] |
| 2,048 relay messages (32 MiB) | 204.92 ms | 207.10 ms | 206.35 ms | +1.1% | 0.989x | 0.992x [0.973, 1.006] | −0.4% | 1.004x | 1.005x [0.982, 1.032] |
| storage: fs_ops | 352.63 ms | 348.65 ms | 354.45 ms | −1.1% | 1.011x | 1.018x [0.962, 1.051] | +1.7% | 0.984x | 0.989x [0.923, 1.027] |
| storage: sqlite | 28.53 ms | 28.93 ms | 29.20 ms | +1.4% | 0.986x | 0.980x [0.943, 1.019] | +0.9% | 0.991x | 0.999x [0.949, 1.061] |
| storage: opus (404 packets, + the PCM digest) | 35.44 ms | 35.58 ms | 35.56 ms | +0.4% | 0.996x | 0.999x [0.982, 1.015] | −0.1% | 1.001x | 1.003x [0.993, 1.017] |

Whole revision (A / C) and against Rust (Rust / C):

| phase | A | C | Rust | A → C | A / C: of medians | A / C: paired median [min, P95] | Rust / C: of medians | Rust / C: paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| one handshake (fresh process), X25519, upload workload | 0.81 ms | 0.79 ms | 1.05 ms | −2.2% | 1.023x | 1.021x [0.970, 1.145] | 1.331x | 1.320x [1.223, 1.407] |
| 16 MiB upload, X25519 | 104.50 ms | 104.52 ms | 145.17 ms | 0.0% | 1.000x | 0.998x [0.974, 1.017] | 1.389x | 1.387x [1.358, 1.419] |
| one handshake (fresh process), X25519MLKEM768, upload workload | 1.06 ms | 1.07 ms | 1.30 ms | +0.5% | 0.995x | 0.995x [0.961, 1.037] | 1.219x | 1.213x [1.173, 1.240] |
| 16 MiB upload, X25519MLKEM768 | 104.47 ms | 104.43 ms | 145.05 ms | 0.0% | 1.000x | 1.001x [0.981, 1.011] | 1.389x | 1.384x [1.360, 1.410] |
| one handshake (fresh process), X25519, DATAGRAM workload | 0.81 ms | 0.79 ms | 1.05 ms | −2.1% | 1.022x | 1.019x [0.969, 1.039] | 1.330x | 1.314x [1.302, 1.373] |
| 10,000 DATAGRAM echoes | 128.50 ms | 126.42 ms | 119.15 ms | −1.6% | 1.016x | 1.018x [0.951, 1.036] | 0.943x | 0.950x [0.876, 0.996] |
| 256 KiB echo stream (+ the 10 MB digest) | 46.73 ms | 46.79 ms | 66.72 ms | +0.1% | 0.999x | 0.995x [0.965, 1.011] | 1.426x | 1.426x [1.394, 1.432] |
| 200 handshakes, X25519 | 118.06 ms | 114.02 ms | 120.80 ms | −3.4% | 1.035x | 1.032x [1.023, 1.045] | 1.059x | 1.060x [1.047, 1.068] |
| 200 handshakes, X25519MLKEM768 | 161.08 ms | 156.88 ms | 158.09 ms | −2.6% | 1.027x | 1.027x [1.012, 1.029] | 1.008x | 1.008x [0.984, 1.031] |
| 2,048 relay messages (32 MiB) | 204.92 ms | 206.35 ms | 286.51 ms | +0.7% | 0.993x | 0.992x [0.979, 1.013] | 1.388x | 1.394x [1.374, 1.435] |
| storage: fs_ops | 352.63 ms | 354.45 ms | 355.82 ms | +0.5% | 0.995x | 1.002x [0.932, 1.052] | 1.004x | 1.014x [0.960, 1.062] |
| storage: sqlite | 28.53 ms | 29.20 ms | 30.39 ms | +2.3% | 0.977x | 0.986x [0.920, 1.040] | 1.041x | 1.062x [0.983, 1.107] ⚑ |
| storage: opus (404 packets, + the PCM digest) | 35.44 ms | 35.56 ms | 59.31 ms | +0.3% | 0.997x | 0.998x [0.992, 1.010] | 1.668x | 1.672x [1.665, 1.742] |

**B's 10,000 DATAGRAM echoes are 6.2% slower than A's (0.942x, B slower in all 9 rounds), and C
is 7.4% faster than B (1.076x paired, C faster in all 9 rounds); A → C is −1.6% (1.016x, C faster
in 8 of 9 rounds).** The B → C step on this phase cannot be read as what the compiler gained, for
these measured reasons:

- per DATAGRAM echo, B and C allocate the same number of heap objects (20.8698) and make the same
  number of RC operations to two decimals (251.7290 and 251.7298: 8 more in C over the 10,000
  echoes); only the payload (backing) allocations differ (11.58 → 9.54);
- in the CPU profiles (100,000 echoes), the benchmark driver's `ClientSide::on_datagram`, which
  this revision does not change, takes 5.5% (A), 11.7% (B) and 5.1% (C) of the samples (self), and
  the driver's Pion code as a whole 17.0%, 23.0% and 16.4%;
- that function's machine code is the same instruction sequence in A, B and C once addresses are
  normalized (280 instructions, 0x433 B); it starts at an address that is 16 mod 32 in A and C and
  0 mod 32 in B (`layout/placement.txt` and the three disassemblies in the evidence).

So the most likely cause of B's DATAGRAM slowdown is where that hot function lands in B's
executable, not the packages or the compiler; this is an inference: no hardware performance
counters were read. The same variants without the echo stream or without the rebinding show the
same pattern ([below](#the-nat-rebinding-no-longer-idles)).

The flagged rows (⚑) and the other phases where the two statistics differ by more than 2 points
(all listed in the evidence's `calc.txt`):

- **`storage: sqlite`, Rust / C** (1.041x of medians, 1.062x paired): per-round values 27.5–30.4 ms
  (C) and 28.9–32.6 ms (Rust), and the two do not move together from round to round; both
  statistics put C ahead.
- **`setup` phases** (not in the tables): the QUIC `setup` ratios against Rust are 12x–885x, where
  a 2-point gap is under 1% of the ratio; A's, B's and C's QUIC `setup` medians are 0.06–4.57 ms,
  read with a 1 µs clock (A / B and A / C up to 3.0 points apart on the upload and DATAGRAM
  workloads' `setup`).
- Also over 2 points, and not in the tables: the relay pipeline's HTTP/1.1 upgrade, B / C (0.974x
  of medians, 0.950x paired, medians 0.08 ms), and `netwatch`, Rust / C (9.55x and 9.60x; Rust's
  includes a tokio runtime start).
- The steady-state phases and the 200 handshakes agree within 0.8 points in every pair.

Reading it:

- **The 200 handshakes gain in both steps:** A → B −3.2% (X25519) / −1.4% (X25519MLKEM768), B → C
  −0.2% / −1.3%, A → C −3.4% / −2.6% (C faster than A in all 9 paired rounds for both groups).
  Against Rust, C is at **1.06x** (X25519, paired min 1.047x) and **1.01x** (X25519MLKEM768,
  paired 1.008x, min 0.984x) from A's 1.02x / 0.98x.
- **The DATAGRAM echoes:** C against Rust 0.943x of medians, 0.950x paired [0.876, 0.996], from A's
  0.927x / 0.928x: still below 0.95x by the ratio of medians.
- **The other steady-state phases stay within 1.1% of A** (upload, echo stream, relay) in both
  steps. Of the storage steps, `opus` stays within 0.4% (+0.3% A → C) and `fs_ops` within the disk
  spread (+0.5% A → C, per-round A / C ratios 0.932–1.052); `sqlite` is 2.3% slower in C than in A
  by the medians (28.53 → 29.20 ms), with per-round A / C ratios from 0.920 to 1.040 (paired
  median 0.986x), so that difference is not separated from the round-to-round spread.
- **Allocation and RC counts (exact, `profile_attr.py`; per unit, process start removed):**

  | unit | heap objects A / B / C | RC operations A / B / C | payload (backing) allocations A / B / C |
  | --- | ---: | ---: | ---: |
  | per DATAGRAM echo | 27.83 / 20.87 / 20.87 | 288.65 / 251.73 / 251.73 | 14.57 / 11.58 / 9.54 |
  | per handshake, X25519 | 1,985.00 / 1,983.00 / 1,983.00 | 6,297.01 / 6,213.01 / 6,029.01 | 192.00 / 191.00 / 75.00 |
  | per handshake, X25519MLKEM768 | 2,077.00 / 2,074.00 / 2,074.00 | 6,689.01 / 6,586.01 / 6,390.01 | 248.00 / 247.00 / 134.00 |
  | per MiB of the X25519 upload | 24,259.00 / 24,189.75 / 24,189.75 | 34,227.50 / 33,284.25 / 33,266.75 | 325.50 / 266.50 / 204.50 |
  | per KiB of the echo stream | 34.29 / 33.55 / 33.59 | 377.25 / 347.21 / 347.73 | 9.04 / 8.26 / 6.09 |

  - **Packages (A → B):** per DATAGRAM echo −25.0% heap objects and −12.8% RC operations, all in
    `quic` (22.58 → 15.62 heap objects, 102.84 → 81.67 RC operations in its listed functions:
    `send_datagram` −6 / −8, `seal_packet` −2 / −12, `receive_on` −1 / −7, `seal_packet_raw`
    +2 / +4); per handshake −84 (X25519) and −103 (X25519MLKEM768) RC operations, again in
    `quic` (`seal_packet` −66, `receive_on` −24, `make_packet_raw` −18, `seal_packet_raw` +26 with
    X25519); per MiB of the upload −2.8% RC operations and −18.1% payload allocations.
  - **Compiler (B → C):** **payload allocations per handshake 191 → 75 (−60.7%; X25519) and
    247 → 134 (−45.7%; X25519MLKEM768)**, per DATAGRAM echo 11.58 → 9.54 (−17.6%), per MiB of the
    upload 266.50 → 204.50 (−23.3%), per KiB of the echo stream 8.26 → 6.09 (−26.3%): #868's
    single-allocation small arrays. Heap objects per handshake, per DATAGRAM echo and per MiB of
    the upload are exactly the same in B and C (the array object itself is still one; per KiB of the
    echo stream 33.5547 against 33.5898); the managed bytes per handshake grow 145,792 → 153,376 B (the inlined elements now count
    as part of the array's own allocation) while the payload bytes fall 298,835 → 291,858 B. RC
    operations per handshake fall 3.0% with both groups (−184 and −196), all in `tls13`'s listed
    functions (1,188.96 → 1,086.94 with X25519: `build_client_hello` −36, `client_ext_body` −20,
    `ByteBuf::reserve` −14, `ByteBuf::to_bytes` −12, `ServerCore::build_flight` −10), #867's
    builtin-call pins; per DATAGRAM echo they are the same to two decimals (251.7290 against
    251.7298), per KiB of the echo stream 347.21 against 347.73.
  - **Whole revision (A → C):** per X25519 handshake −2 heap objects, −268 RC operations (−4.3%)
    and −117 payload allocations (−60.9%); per DATAGRAM echo −6.96 heap objects (−25.0%), −36.92
    RC operations (−12.8%) and −5.02 payload allocations (−34.5%).
- **CPU (`--profile=cpu`, 3,000 handshakes):** X25519 2,252 (A) → 2,207 (B) → 2,193 (C) samples;
  Curve25519 (X25519 + Ed25519, C) 41.6% → 39.0% → 38.3% of the samples outside the profiler's
  own, SHA-256 / HMAC / HKDF 15.4% → 14.9% → 15.7%, RC 10.0% → 10.6% → 10.4%, allocator 3.4% →
  3.8% → 3.5%; X25519MLKEM768 3,032 → 2,897 → 2,900 samples. With `crypto_accel` 0.1.13 the
  largest Curve25519 functions are `x25519_fe64` (11.9% self in C), `ed64_verify_core` (11.0%)
  and `ge64_scalarmult_base` (6.1%). The DATAGRAM profile (100,000 echoes: 1,915 / 1,999 / 1,874
  samples): kernel / libc / `udp` bridge 33.1% / 31.0% / 32.6%, SHA-256 19.8% / 18.3% / 20.2%,
  driver Pion code 17.0% / 23.0% / 16.4%, AES-GCM 9.7% / 9.8% / 9.8%, `quic` Pion code 7.8% /
  6.8% / 8.6%, RC 7.4% / 6.1% / 6.8%, allocator 2.3% / 1.7% / 1.4%.
- Stripped executable: +38,592 B for the packages, −2,768 B for the compiler (+35,824 B, +1.7%,
  A → C); peak RSS of A and B within 0.13 MiB of C's on every workload; cold `--release` build
  4.30 s (`d989effa`) against 4.22 s (`9ec77195`).

### The echo phase split: digest and stream

The worst steady-state phase on the EPYC host at the previous revision (`4d56f1dd`, not re-run at
this one) is the 256 KiB echo stream at 0.74x (11.37 against 8.43 ms). The phase clock starts at the last DATAGRAM echo, so it holds two
things on both sides: the client's digest of all 10,000 echoed payloads (each regenerated with
`pattern(k, 1000)` and fed to SHA-256: 10 MB) and the 256 KiB stream echo itself. Both drivers
time the digest loop on its own as `digest_us` (since `4d56f1dd`; the work is unchanged). Its bounds: the clock
is read right before and right after the 10,000-iteration loop of `pattern` + `update`, so
`digest_us` excludes the `finalize`, the hex encoding and the `datagrams ...` line; on the Rust
side it includes `Sha256::new()`, on the Pion side the hasher (`dgram_hash`) is built with the
client. The remainder `echo_us − digest_us` (per round) is therefore the 256 KiB stream echo plus
that `finalize` and formatting. Medians of the 9 benchmark rounds (the medians of the parts do not
add up exactly to the median of the whole):

EPYC host, previous revision (`4d56f1dd`, its B; not re-run at this revision):

| part of `echo_us` | Pion (`4d56f1dd`) | Rust | Pion − Rust | Rust / Pion: of medians | paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: |
| 10 MB DATAGRAM digest (`pattern` + SHA-256, `digest_us`) | 9.45 ms | 7.11 ms | +2.34 ms | 0.753x | 0.753x [0.734, 0.755] |
| remainder: 256 KiB stream echo + digest `finalize` / formatting (`echo_us` − `digest_us`) | 1.90 ms | 1.32 ms | +0.58 ms | 0.696x | 0.702x [0.633, 0.722] |
| whole echo phase (`echo_us`) | 11.37 ms | 8.43 ms | +2.94 ms | 0.742x | 0.742x [0.716, 0.749] |

Xeon host, this revision (C; A and B of the same rounds for reference):

| part of `echo_us` | Pion (C) | Rust | Pion − Rust | Rust / Pion: of medians | paired median [min, P95] | A | B |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10 MB DATAGRAM digest (`pattern` + SHA-256, `digest_us`) | 41.51 ms | 61.54 ms | −20.03 ms | 1.483x | 1.483x [1.455, 1.488] | 41.41 ms | 41.57 ms |
| remainder: 256 KiB stream echo + digest `finalize` / formatting (`echo_us` − `digest_us`) | 5.33 ms | 5.17 ms | +0.16 ms | 0.970x | 0.962x [0.914, 1.010] | 5.37 ms | 5.43 ms |
| whole echo phase (`echo_us`) | 46.79 ms | 66.72 ms | −19.93 ms | 1.426x | 1.426x [1.394, 1.432] | 46.73 ms | 47.10 ms |

On the Xeon host A, B and C are within 0.4% of each other on the digest (A / C 0.998x, B / C
1.002x of medians) and the whole echo phase (0.999x, 1.007x). The remainder, 5.3–5.4 ms in all
three, varies more from round to round (A / C 1.007x of medians against 0.981x paired, per-round
0.867–1.086; A / B 0.990x against 0.955x: both pairs differ by more than 2 points), so no change
in it is claimed.

**Measured in the 9 benchmark rounds on the EPYC host at `4d56f1dd`: the `echo_us` medians differ by 2.94 ms
(11.37 against 8.43 ms), the `digest_us` medians by 2.34 ms (9.45 against 7.11 ms; 79.7% of the
`echo_us` difference), and the medians of the per-round remainder by 0.58 ms (1.90 against
1.32 ms, 0.70x).** To split the digest further, `digest/` in that revision's evidence holds two small
diagnostic programs, separate from the benchmark, that run the driver's exact `pattern` and the
same SHA-256 implementation as each side (`crypto_accel`'s `Sha256Accel`; the `sha2` crate
0.10.9), three ways, 21 rounds per process, three processes alternating per side, on the same VMs
right after the benchmark (both print the benchmark's `datagrams ... sha256=2a74240c...` digest).
The full and SHA-256-only timings cover the whole job, hasher creation and `finalize` included
(unlike `digest_us`):

EPYC host (`4d56f1dd`; median of 63 rounds per side):

| part | Pion | Rust | Pion − Rust | Rust / Pion |
| --- | ---: | ---: | ---: | ---: |
| `pattern` + SHA-256 update, as the driver does it | 9.43 ms | 7.00 ms | +2.43 ms | 0.742x |
| 10,000 × `pattern(k, 1000)` alone | 4.48 ms | 2.03 ms | +2.45 ms | 0.454x |
| SHA-256 of the 10,000 prebuilt patterns alone | 5.12 ms | 5.03 ms | +0.09 ms | 0.982x |

Xeon host (`4d56f1dd`):

| part | Pion | Rust | Pion − Rust | Rust / Pion |
| --- | ---: | ---: | ---: | ---: |
| `pattern` + SHA-256 update, as the driver does it | 41.37 ms | 60.99 ms | −19.62 ms | 1.474x |
| 10,000 × `pattern(k, 1000)` alone | 6.85 ms | 4.03 ms | +2.82 ms | 0.588x |
| SHA-256 of the 10,000 prebuilt patterns alone | 34.52 ms | 57.01 ms | −22.49 ms | 1.652x |

- **In the diagnostic, the EPYC difference is in `pattern`, not in SHA-256.** With SHA-NI on
  both sides SHA-256 alone takes 5.12 against 5.03 ms for 10 MB (+0.09 ms, 0.98x), the 10,000
  patterns alone 4.48 ms in Pion against 2.03 ms in Rust (+2.45 ms), and the two together, as the
  driver runs them, 9.43 against 7.00 ms (+2.43 ms). These are separate processes and loops from
  the benchmark's, so they show where the benchmark's 2.34 ms `digest_us` difference comes from
  but do not divide it exactly. `pattern` is a byte-at-a-time loop (`out[i] = ((id * 131 + i * 7 + 13) & 255)`) over a
  fresh 1000-byte buffer. In `4d56f1dd`'s executable it is scalar: the bounds check is hoisted out of the
  loop, which is unrolled four times with one multiply and one byte store per byte (`objdump` of
  `shell_e2e_fn_pattern`; Pion does not auto-vectorize, by design). The Rust one runs 2.2x
  (EPYC) and 1.7x (Xeon) faster; its machine code was not inspected here. It is also 17.4–20.9% of the EPYC
  DATAGRAM process's CPU (self, the largest Pion function there), where the driver regenerates
  each pattern to send it and again to check its echo.
- **On the Xeon host the same digest favours Pion by 20 ms** because there neither side has SHA
  extensions and `crypto_accel`'s AVX2 SHA-256 (`sha256_avx2`) beats the `sha2` crate's software
  path (34.52 against 57.01 ms); `pattern` costs Pion 2.82 ms more there too.
- **The remainder** (the 256 KiB stream echo plus the digest's `finalize` and formatting) is
  1.90 against 1.32 ms on the EPYC host (`4d56f1dd`) and 5.33 against 5.17 ms (0.97x) on the Xeon
  host (this revision). The no-DATAGRAM variant below, whose echo phase has no digest, gave EPYC
  1.99 against 1.53 ms at `4d56f1dd` (Xeon, this revision: 4.82 against 4.65 ms). In
  a CPU profile of the Pion side only, of a 16 MiB echo without DATAGRAMs (`quic-dgram x25519 0 -1
  16777216`; there is no comparable breakdown of the Rust side), the driver's
  `ClientSide::pump` is 73.1–75.3% of the process, self, on the Xeon host (A, B and C; 72.3–81.9%
  on both hosts at the previous revision): it fills each 64 KiB
  chunk byte by byte with `echo_byte(i) = (i * 31 + i / 257) & 255` and, when the stream takes
  only part of it, builds the next chunk again from the first unsent byte. The Rust twin runs the
  same loop (`.collect()` of the same expression); how many bytes each side regenerates depends on
  how much each QUIC stack accepts per write, which these runs do not count.
- So most of the EPYC echo-phase difference is the digest, and the diagnostic puts the digest's
  difference in `pattern`, a driver loop both twins run the same way. How the 0.58 ms remainder
  splits between the QUIC stream and the driver's `echo_byte` generation is not measured on the
  Rust side. Those loops are not changed here (it would change what every earlier revision
  measured).

### The NAT rebinding no longer idles

`quic` 0.3.7 already keeps the congestion controller and the RTT estimate when only the peer's
port changes; this revision changes nothing there. The same variants as at the previous
revisions, A, B, C and Rust interleaved, 1 warm-up + 6 runs each, medians (`quic-dgram x25519 <n>
<rebind_at> <echo>`, whole process; wall − CPU is the median wall time minus the median CPU time;
the voluntary context switches are each process's own `ru_nvcsw`; the DATAGRAM and echo phases are
the program's own timing):

Xeon host, this revision:

| variant | wall − CPU, A / B / C / Rust | voluntary context switches, A / B / C / Rust | DATAGRAM phase, A / B / C / Rust | echo phase, A / B / C / Rust |
| --- | ---: | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 0.27 / 0.28 / 0.25 / 0.28 ms | 1 / 1 / 1 / 1 | 128.05 / 136.08 / 125.71 / 119.95 ms | — |
| 10,000 echoes, no rebinding, no echo stream | 0.24 / 0.33 / 0.25 / 0.27 ms | 1 / 1 / 1 / 1 | 128.45 / 135.87 / 126.30 / 119.89 ms | — |
| handshake and close only | 0.20 / 0.14 / 0.14 / 0.23 ms | 1 / 1 / 1 / 1 | — | — |
| no DATAGRAM, 256 KiB echo stream | 0.19 / 0.16 / 0.13 / 0.22 ms | 1 / 1 / 1 / 1 | — | 4.86 / 4.93 / 4.82 / 4.65 ms |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 0.24 / 0.27 / 0.25 / 0.28 ms | 1 / 1 / 1 / 1 | 130.17 / 135.99 / 125.78 / 118.31 ms | 46.90 / 46.89 / 46.77 / 66.83 ms |
| 16 MiB upload (`quic-stream`) | 3.42 / 3.42 / 3.41 / 0.25 ms | 4 / 4 / 4 / 1 | — | — |

EPYC host, previous revision (not re-run at this one; A = `b603ac20`, B = `4d56f1dd`):

| variant | wall − CPU, A / B / Rust | voluntary context switches, A / B / Rust | DATAGRAM phase, A / B / Rust | echo phase, A / B / Rust |
| --- | ---: | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 0.10 / 0.11 / 0.10 ms | 1 / 1 / 1 | 58.00 / 57.38 / 51.96 ms | — |
| 10,000 echoes, no rebinding, no echo stream | 0.11 / 0.11 / 0.11 ms | 1 / 1 / 1 | 57.86 / 57.45 / 51.91 ms | — |
| handshake and close only | 0.12 / 0.09 / 0.09 ms | 1 / 1 / 1 | — | — |
| no DATAGRAM, 256 KiB echo stream | 0.11 / 0.09 / 0.11 ms | 1 / 1 / 1 | — | 1.90 / 1.99 / 1.53 ms |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 0.10 / 0.09 / 0.11 ms | 1 / 1 / 1 | 57.93 / 57.39 / 52.13 ms | 11.43 / 11.51 / 8.47 ms |
| 16 MiB upload (`quic-stream`) | 2.21 / 2.21 / 15.35 ms | 3 / 3 / 15.5 | — | — |

On the Xeon host, with and without the rebinding the DATAGRAM phase is the same within 0.6 ms in
each implementation (A 128.05 / 128.45, B 136.08 / 135.87, C 125.71 / 126.30, Rust 119.95 /
119.89 ms), and every DATAGRAM process waits 0.24–0.33 ms in all, with one voluntary context
switch: the rebinding does not idle. **B's DATAGRAM slowdown shows up in every DATAGRAM variant**
(4.5–6.3% slower than A, 7.6–8.2% slower than C, with and without the rebinding and the echo
stream), consistent with the placement of `ClientSide::on_datagram` described in
[A/B/C](#abc-quic-039-crypto_accel-0113-and-pionc-9ec77195); without DATAGRAMs it does not (echo
stream only: 4.86 / 4.93 / 4.82 ms; 16 MiB upload, whole process: 112.50 / 112.91 / 112.45 ms). The 16 MiB upload keeps
3.4 ms of wall time over CPU time in A, B and C (4 voluntary context switches), Rust 0.25 ms. At
the previous revision the EPYC host showed the same picture (DATAGRAM phase within 0.6 ms with and
without the rebinding, 0.09–0.11 ms of waiting); Rust's EPYC upload waited 15.35 ms (15.5
voluntary context switches) in that diagnostic, against 0.61–0.67 ms in the benchmark medians
(see the EPYC section).

### A second host: AMD EPYC with SHA-NI and VAES

**This section is the previous revision's measurement (`4d56f1dd`), not this one's.** No VM of
this type could be started for this revision, so nothing below was measured with `quic` 0.3.9,
`crypto_accel` 0.1.13 or `pionc` `9ec77195`, and the Xeon results above are not carried over to
this host. Here "Pion" is `4d56f1dd` (that revision's B) and A is `b603ac20`, both built by
`pionc` `d989effa`.

That revision's script, builds and rounds on an idle AMD EPYC 9B45 cloud VM (a reused
instance, up 2 h 07 min when the measurement script started; 48 CPUs; SHA-NI, VAES, AVX-512, BMI2, ADX; same
Ubuntu image, libzstd and rustc). Idleness is checked only by the 1-minute load average before the
measured rounds (0.93; 1.56 after; its 5- and 15-minute averages were still 4.63 and 11.66) and
evened out by the alternating rounds. Its SHA-256 runs through `sha256_ni` in both Pion builds
(and through SHA-NI in the Rust `sha2`), and its AES-GCM through the VAES kernels:

| workload | phase | Pion (`4d56f1dd`) | Rust | Pion vs Rust | A (`b603ac20`) |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | setup | 1.51 ms | 23.09 ms | 15.30x | 1.60 ms |
|  | handshake | 0.38 ms | 0.49 ms | 1.27x | 0.38 ms |
|  | 16 MiB upload | 30.45 ms | 28.90 ms | **0.95x** | 30.28 ms (0.95x) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | setup | 1.52 ms | 23.11 ms | 15.23x | 1.61 ms |
|  | handshake | 0.46 ms | 0.56 ms | 1.23x | 0.50 ms |
|  | 16 MiB upload | 30.32 ms | 28.75 ms | **0.95x** | 30.34 ms (0.95x) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | setup | 0.10 ms | 22.19 ms | — | 0.09 ms |
|  | handshake | 0.39 ms | 0.46 ms | 1.18x | 0.45 ms |
|  | 10,000 DATAGRAM echoes | 57.45 ms | 51.54 ms | **0.90x** | 58.01 ms (0.89x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 11.37 ms | 8.43 ms | **0.74x** | 11.40 ms (0.74x) |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 22.19 ms | — | 0.02 ms |
|  | 200 handshakes | 44.40 ms | 42.21 ms | **0.95x** | 46.92 ms (0.90x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 22.20 ms | — | 0.02 ms |
|  | 200 handshakes | 57.83 ms | 53.54 ms | **0.93x** | 60.29 ms (0.89x) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | setup | 1.56 ms | 0.82 ms | 0.53x | 1.53 ms |
|  | handshake | 0.04 ms | 0.04 ms | 1.05x | 0.04 ms |
|  | 2,048 relay messages (32 MiB) | 58.42 ms | 56.21 ms | **0.96x** | 58.10 ms (0.97x) |
| storage + media (netwatch, fs_ops, sqlite, opus) | netwatch | 0.09 ms | 0.72 ms | 7.80x | 0.10 ms |
|  | fs_ops | 290.10 ms | 290.44 ms | 1.00x | 288.67 ms |
|  | sqlite | 19.28 ms | 19.88 ms | 1.03x | 19.37 ms |
|  | opus (404 packets, + the PCM digest) | 13.15 ms | 16.84 ms | 1.28x | 13.15 ms |

The same phases with both statistics (B = `4d56f1dd`; ⚑ as above: the single handshakes, whose
A, B and Rust rounds do not move together, and the fsync-bound `fs_ops` / `sqlite` steps, per-round
ratios 0.902–1.125; the steady-state phases and the 200 handshakes agree within 0.8 points):

| phase | A | B | Rust | A → B | A / B: of medians | A / B: paired median [min, P95] | Rust / B: of medians | Rust / B: paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| one handshake (fresh process), X25519, upload workload | 0.38 ms | 0.38 ms | 0.49 ms | 0.0% | 1.000x | 1.015x [0.877, 1.167] | 1.274x | 1.259x [1.018, 1.493] |
| 16 MiB upload, X25519 | 30.28 ms | 30.45 ms | 28.90 ms | +0.5% | 0.995x | 1.002x [0.991, 1.007] | 0.949x | 0.949x [0.934, 1.982] |
| one handshake (fresh process), X25519MLKEM768, upload workload | 0.50 ms | 0.46 ms | 0.56 ms | −8.6% | 1.095x | 1.047x [0.910, 1.206] ⚑ | 1.229x | 1.182x [0.989, 1.396] ⚑ |
| 16 MiB upload, X25519MLKEM768 | 30.34 ms | 30.32 ms | 28.75 ms | 0.0% | 1.000x | 1.000x [0.991, 1.023] | 0.948x | 0.948x [0.935, 1.955] |
| one handshake (fresh process), X25519, DATAGRAM workload | 0.45 ms | 0.39 ms | 0.46 ms | −12.8% | 1.147x | 1.125x [0.869, 1.410] ⚑ | 1.175x | 1.138x [1.023, 1.337] ⚑ |
| 10,000 DATAGRAM echoes | 58.01 ms | 57.45 ms | 51.54 ms | −1.0% | 1.010x | 1.010x [1.002, 1.021] | 0.897x | 0.897x [0.889, 0.901] |
| 256 KiB echo stream (+ the 10 MB digest) | 11.40 ms | 11.37 ms | 8.43 ms | −0.3% | 1.003x | 1.004x [0.976, 1.013] | 0.742x | 0.742x [0.716, 0.749] |
| 200 handshakes, X25519 | 46.92 ms | 44.40 ms | 42.21 ms | −5.4% | 1.057x | 1.054x [1.043, 1.066] | 0.951x | 0.948x [0.940, 0.957] |
| 200 handshakes, X25519MLKEM768 | 60.29 ms | 57.83 ms | 53.54 ms | −4.1% | 1.043x | 1.042x [1.034, 1.050] | 0.926x | 0.926x [0.916, 0.931] |
| 2,048 relay messages (32 MiB) | 58.10 ms | 58.42 ms | 56.21 ms | +0.6% | 0.994x | 0.995x [0.989, 1.002] | 0.962x | 0.967x [0.960, 0.981] |
| storage: fs_ops | 288.67 ms | 290.10 ms | 290.44 ms | +0.5% | 0.995x | 1.019x [0.919, 1.125] ⚑ | 1.001x | 1.018x [0.902, 1.063] |
| storage: sqlite | 19.37 ms | 19.28 ms | 19.88 ms | −0.5% | 1.005x | 1.007x [0.936, 1.057] | 1.031x | 1.010x [0.914, 1.081] ⚑ |
| storage: opus (404 packets, + the PCM digest) | 13.15 ms | 13.15 ms | 16.84 ms | 0.0% | 1.000x | 1.002x [0.990, 1.008] | 1.281x | 1.281x [1.262, 1.286] |

North-Star steady state on this host at `4d56f1dd`: 0.74x–0.96x (A 0.74x–0.97x); the worst phase is the echo
stream (0.74x in A and `4d56f1dd`; [split above](#the-echo-phase-split-digest-and-stream): the `digest_us`
medians differ by 2.34 ms of the 2.94 ms, and a separate diagnostic puts the digest's difference
in its `pattern` loop), then the DATAGRAM echoes (0.90x). Pion's
peak RSS is lower on all seven workloads (4.5–10.0 against 7.1–12.4 MiB). The CPU profile of `4d56f1dd`
attributes the X25519 handshakes to Curve25519 55.9% (A 53.3%; `x25519_fe64` 21.3% self), the
kernel / libc / `udp` bridge 10.1%, SHA-256 / HMAC / HKDF 8.9% and RC 7.3% (A 8.8%), the
allocator 2.3% (A 4.0%); the DATAGRAM process to the kernel / libc / `udp` bridge 35.1%, the
driver 25.6% (`pattern` 17.4% self, `ClientSide::on_datagram` 6.6%), `quic` 9.9%, AES-GCM 9.4%,
SHA-256 7.8% and RC 6.5%. The allocation and RC counts per handshake were the same as on the Xeon
host (A → `4d56f1dd`: 2,592 → 1,985 heap objects, 7,630 → 6,297 RC operations with X25519); per
echo 27.83 heap objects and 292.69 → 288.64 RC operations.

**The Rust uploads on this host were bimodal:** each round's `upload` phase is either 28.1–29.0 ms
or 59.2–59.5 ms, and 4 (X25519) and 2 (X25519MLKEM768) of the 9 rounds took the slow mode (whole
process about 31 ms longer, as CPU-idle wall time: median wall minus median CPU time 15.35 ms and
a median of 15.5 voluntary context switches in the 6 diagnostic runs of the NAT section, against
0.61–0.67 ms in the benchmark medians). The medians (28.90 and 28.75 ms) are the fast mode, so the 0.95x of the
EPYC uploads compares Pion with Rust's fast rounds (paired P95 1.955x–1.982x shows the slow ones).
No Pion round of either upload took longer than 31 ms.

**Next highest-leverage items** (C on the Xeon host: DATAGRAM echoes 0.94x, every other tabled
phase 1.00x or above; the EPYC host's last measurement, at `4d56f1dd`: echo stream 0.74x, DATAGRAM
0.90x, upload 0.95x, handshakes 0.95x / 0.93x, to be re-measured with this revision first):

1. the DATAGRAM transmit / receive path: the kernel / libc / `udp` bridge is 32.6% of C's DATAGRAM
   process CPU on the Xeon host (35.1% on the EPYC host at `4d56f1dd`), one `sendmsg` per datagram
   on both sides;
2. byte-at-a-time generation loops in the driver (`pattern` 10.4% of C's Xeon DATAGRAM CPU, self,
   17.4% on the EPYC host at `4d56f1dd`; `ClientSide::pump` 75.3% of a 16 MiB echo in C, Pion side
   only): work both twins do, compiled scalar on the Pion side;
3. Curve25519 for the handshakes: 38.3% of C's X25519 `quic-hs` CPU on the Xeon host (55.9% on the
   EPYC host at `4d56f1dd`, before `crypto_accel` 0.1.13); RC + allocator are 13.9% of it, and per
   handshake the largest remaining sites are `asn1` (361 heap objects, 932 RC operations: the
   server certificate's parse), `quic` (675 / 1,612) and `tls13` (524 / 1,087).

### Same compression on both sides

Both encoders use zstd level 3 with a 2 MiB window (`window_log = 21`), and `bench_compare.py`
checks every run's output bytes (constant across rounds, within 5% of Rust's; A, B and C produce the
same bytes). On the Xeon host the two libzstd versions differ slightly:

| workload | Pion (system libzstd 1.5.5) | Rust (bundled libzstd 1.6.0) |
| --- | ---: | ---: |
| 16 MiB QUIC upload | 967,499 B (+0.20%) | 965,527 B |
| 32 MiB relay pipeline | 2,010,425 B (+0.05%) | 2,009,395 B |

On a Debian 13 host (system libzstd 1.5.7) the Pion side produces exactly 965,527 B and
2,009,395 B, the same as the Rust crate. Before the revision that moved the Pion side to the libzstd bridge, it used the pure-Pion `zstd`
package (985,681 B and 1,982,190 B).

### Summary

Xeon host, this revision (C); the EPYC host was last measured at `4d56f1dd` (see
[A second host](#a-second-host-amd-epyc-with-sha-ni-and-vaes)) and is not summarized here.

- **Binary size:** Pion's stripped executable is 2,175,744 B (2.07 MiB) against 7,488,224 B
  (7.14 MiB), 70.9% smaller, and it also carries the `protocols` capabilities the Rust twin does
  not have.
- **Peak RSS:** 4.9–10.4 MiB for Pion against 6.9–12.1 MiB for Rust; Pion is lower on all seven
  workloads.
- **Process start-up:** Pion needs 0.06–4.51 ms before the first handshake byte, Rust
  51.2–53.6 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state (no SHA extensions on this host):** Pion is ahead on the phases that hash bulk
  data (upload 1.39x, relay 1.39x, echo stream with the DATAGRAM digest 1.43x); Rust is ahead on
  the QUIC DATAGRAM path (0.943x of medians, 0.950x paired, Rust ahead in every round).
- **Handshakes:** one handshake in a fresh process is at 1.33x (X25519) and 1.22x
  (X25519MLKEM768); repeated in one process, **1.06x** and **1.01x**.
- **This revision (A → C):** `quic` 0.3.9 takes 25.0% of the heap objects and 12.8% of the RC
  operations out of every DATAGRAM echo (A → B), and `pionc` `9ec77195` (#868) 60.7% of the payload
  allocations out of every X25519 handshake (191 → 75; B → C) and, with #867, 3.0% of its RC
  operations. The 200 handshakes get 3.4% (X25519) and 2.6% (X25519MLKEM768) faster, every paired
  round with C ahead, and X25519MLKEM768 passes Rust (0.98x → 1.01x); the DATAGRAM echoes get
  1.6% faster (0.93x → 0.94x against Rust), with B 6.2% slower than A there, most likely through
  the placement of an unchanged driver function (an inference, see
  [A/B/C](#abc-quic-039-crypto_accel-0113-and-pionc-9ec77195)). The other steady-state phases stay
  within 1.1% of A, the stripped executable grows by 35,824 B (+1.7%: +38,592 B for the packages,
  −2,768 B for the compiler) and the cold `--release` build takes 4.22 s against 4.30 s.

An earlier revision of this README published a macOS ARM64 run (shared host, load 13–22) in which
Pion was ahead on four of the five whole-process wall times. That run timed whole processes only,
with the Rust TLS start-up inside them and with the Pion zstd window smaller than libzstd's, so
its ratios are not comparable with the steady-state phases above and are no longer quoted.

## Downstream resolution notes

Taking the latest tag of every package with `pionc add --registry` resolves fine. Each tag,
however, brings its own siblings (`../crypto`, `../netaddr`, `../crypto_accel`, ...) from its own
commit. Without a pin, `tls13` and `mainline_dht` fail to type-check (`E_TYPE_MISMATCH` on
`crypto::CryptoError`), and packages such as `asn1` are linked once per commit
(`W_DUPLICATE_PACKAGE`). Pinning those packages at the root, as `pion/pion.toml` does, unifies
them; `json = { std = true }` makes the root and `updater` 0.3.6 share the standard library's copy,
and `dial = { std = true }` gives the `http_client` check the standard library's TCP connect.
