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
Use the published `AFK-surf/pion@1c9c44f7` toolchain pinned by CI, with its installed
`share/pion/std` or a matching checkout in `PION_SRC`. The first build needs network access.
The 24 Git entries in `pion/pion.lock` include `crypto` 0.8.4, `iroh_endpoint` 0.3.8, `quic` 0.3.15,
`updater` 0.3.6 and `flate` 0.1.6. The last two share a commit, which also supplies
`semver` through a sibling path. Root pins keep `asn1`, `mlkem768`, `mlkem_core` and
`sha3` at the `tls13-v0.6.5` commit across consumers, including `tls13` 0.6.6 and
`crypto_accel` 0.1.16. Check for duplicate packages with `pionc check --json` and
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
- on Linux, before measuring, the trampoline must read `/bin/true`'s own peak RSS (under 16 MiB) and not the runner's;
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
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.16: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and the tables below use that same end point.

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On Xeon all 32 combinations passed. A, B0, B1 and Rust each ran as server
and client with both key exchange groups. Within each group:

- the client's stdout is byte-identical across all pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (the system libzstd's frames decoded by the
  Rust crate's libzstd, and the reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

A is [`add93c5b`](https://github.com/AFK-surf/pion-native/commit/add93c5bc0d4ffd2697f69058b4e8bbc27f4d513).
B keeps the same shell code and `zstd` 0.1.1. It updates `crypto_accel` 0.1.15 → 0.1.16,
`quic` 0.3.14 → 0.3.15 and `iroh_endpoint` 0.3.7 → 0.3.8 together at
[`5c1192e9`](https://github.com/AFK-surf/pion-packages/commit/5c1192e9b4bb595fae8a9549aee8c7961339e0f6).
These timings measure the combined change. X means X25519 and PQ means X25519MLKEM768.

Both Linux x86-64 hosts ran byte-identical copies of each executable.
A and B used the published `pionc` `1c9c44f7d3a92360c327e982129c0a49d164cedf`
with `--release` and GNU ld 2.42. Rust used rustc 1.100.1, LLD 23.1.5,
`--release --locked`, fat LTO and one codegen unit. On each host all 18 UDP
server/client/group combinations passed. Each workload ran once to warm up, then
nine times in alternating A, B, Rust and reverse order. All 210 runs per host
matched stdout within each workload. No sessions resumed or DATAGRAMs needed retries.
Upload and relay compressed to 967,499 and 2,010,425 bytes in both Pion builds,
versus 965,527 and 2,009,395 bytes in Rust.

Values are medians [min, nearest-rank P95] across nine rounds, so P95 is the maximum.
Each comparison gives the ratio of medians (percent above or below 1), the median
[min, P95] of within-round ratios and B's strict wins. Above 1 favors B.
Ranges crossing 1 show mixed outcomes. Process times use the runner's 0.01 ms
readings. Peak RSS and stripped size use decimal MB and KB. Size is measured once.
The echo clock includes the digest, which is subtracted within each round for
the stream alone. The 13 rows overlap and should not be summed.

### Intel Xeon at 2.20 GHz

Linux 6.6.159+, 12 logical CPUs. One-minute load went from 2.61 to 2.12,
`nr_throttled` stayed at zero and the RSS probe read 1,280 KiB.

B beat Rust on all 13 phase medians and all seven process wall and CPU medians.
Relative to A, 200 X saved 0.529 ms and 200 PQ saved 4.514 ms. DATAGRAM echoes,
echo including digest, netwatch and file operations took longer. DATAGRAM and
storage also took longer by both process clocks. Relay and storage used more
peak memory than Rust.

#### Phase times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 101.9070 [100.1710, 107.6220] | 101.8690 [99.5160, 109.8370] | 145.2450 [144.0350, 150.2970] | 1.0004× (+0.04%) · 1.0031 [0.9491, 1.0365] · 5/9 | 1.4258× (+42.58%) · 1.4291 [1.3539, 1.4581] · 9/9 |
| Upload PQ | 100.6900 [99.0350, 112.6640] | 99.7560 [99.3010, 102.6670] | 143.9250 [143.0800, 146.4650] | 1.0094× (+0.94%) · 1.0068 [0.9913, 1.1334] · 6/9 | 1.4428× (+44.28%) · 1.4403 [1.4199, 1.4560] · 9/9 |
| 10,000 DATAGRAM echoes | 118.2040 [116.7870, 120.9460] | 118.9060 [117.0040, 121.5600] | 121.5630 [117.9710, 129.3740] | 0.9941× (-0.59%) · 0.9981 [0.9834, 1.0143] · 3/9 | 1.0223× (+2.23%) · 1.0208 [0.9718, 1.0946] · 8/9 |
| Echo + digest | 43.6870 [43.5290, 44.5420] | 43.6970 [43.4390, 44.0000] | 66.6330 [66.1620, 67.5140] | 0.9998× (-0.02%) · 1.0001 [0.9923, 1.0224] · 5/9 | 1.5249× (+52.49%) · 1.5249 [1.5102, 1.5452] · 9/9 |
| Digest | 38.7500 [38.5600, 39.4700] | 38.6860 [38.6300, 39.0220] | 61.4490 [61.0450, 62.5490] | 1.0017× (+0.17%) · 1.0005 [0.9926, 1.0211] · 5/9 | 1.5884× (+58.84%) · 1.5875 [1.5781, 1.6047] · 9/9 |
| Echo less digest | 4.9860 [4.8480, 5.2570] | 4.9780 [4.7590, 5.2090] | 5.1360 [4.9650, 5.4270] | 1.0016× (+0.16%) · 0.9940 [0.9480, 1.0904] · 4/9 | 1.0317× (+3.17%) · 1.0489 [0.9965, 1.0852] · 7/9 |
| 200 X | 110.6830 [109.9320, 111.6990] | 110.1540 [109.5260, 111.2850] | 121.7390 [120.2740, 123.4980] | 1.0048× (+0.48%) · 1.0057 [0.9954, 1.0087] · 8/9 | 1.1052× (+10.52%) · 1.1078 [1.0919, 1.1211] · 9/9 |
| 200 PQ | 152.8750 [151.5420, 153.8010] | 148.3610 [147.4590, 149.9550] | 157.0790 [155.3380, 163.1910] | 1.0304× (+3.04%) · 1.0274 [1.0209, 1.0376] · 9/9 | 1.0588× (+5.88%) · 1.0571 [1.0473, 1.0910] · 9/9 |
| Relay transfer | 200.7620 [197.0130, 208.5190] | 198.3110 [196.7710, 216.0230] | 288.8790 [286.5790, 304.4490] | 1.0124× (+1.24%) · 0.9953 [0.9502, 1.0203] · 3/9 | 1.4567× (+45.67%) · 1.4513 [1.3598, 1.4931] · 9/9 |
| Netwatch | 0.1499 [0.1427, 0.1630] | 0.1502 [0.1446, 0.1638] | 1.5045 [1.4517, 1.6933] | 0.9979× (-0.21%) · 0.9957 [0.9488, 1.1243] · 3/9 | 10.0143× (+901.43%) · 10.0733 [9.2195, 11.7114] · 9/9 |
| File operations | 373.3198 [363.2684, 385.4633] | 381.0751 [367.0496, 394.0936] | 385.7439 [380.8796, 397.6868] | 0.9796× (-2.04%) · 0.9781 [0.9404, 1.0422] · 3/9 | 1.0123× (+1.23%) · 1.0175 [0.9811, 1.0509] · 8/9 |
| SQLite | 31.0069 [29.5131, 43.7673] | 30.1319 [29.2862, 31.2266] | 31.5436 [30.7807, 34.1556] | 1.0290× (+2.90%) · 1.0171 [0.9809, 1.4583] · 7/9 | 1.0469× (+4.69%) · 1.0536 [1.0100, 1.1254] · 9/9 |
| Opus | 34.7425 [34.5952, 36.7528] | 34.7271 [34.6541, 35.3278] | 59.2139 [58.9674, 59.9570] | 1.0004× (+0.04%) · 1.0018 [0.9824, 1.0572] · 5/9 | 1.7051× (+70.51%) · 1.7038 [1.6793, 1.7302] · 9/9 |

#### Process times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X WALL | 111.1500 [109.5800, 116.8300] | 111.0100 [108.6000, 119.2000] | 205.8300 [201.8300, 208.2900] | 1.0013× (+0.13%) · 1.0042 [0.9523, 1.0345] · 5/9 | 1.8542× (+85.42%) · 1.8444 [1.7391, 1.8649] · 9/9 |
| Upload X CPU | 106.8200 [105.1400, 112.4500] | 105.9700 [104.2700, 114.9300] | 204.5300 [200.6400, 207.1100] | 1.0080× (+0.80%) · 1.0045 [0.9498, 1.0355] · 7/9 | 1.9301× (+93.01%) · 1.9103 [1.7933, 1.9493] · 9/9 |
| Upload PQ WALL | 110.0800 [108.1900, 121.9500] | 108.9700 [108.5100, 111.6600] | 202.0500 [201.0100, 205.1600] | 1.0102× (+1.02%) · 1.0089 [0.9949, 1.1225] · 6/9 | 1.8542× (+85.42%) · 1.8523 [1.8329, 1.8727] · 9/9 |
| Upload PQ CPU | 105.7400 [103.8600, 116.5900] | 104.3600 [104.1500, 106.2100] | 200.8600 [199.8900, 203.9700] | 1.0132× (+1.32%) · 1.0087 [0.9963, 1.1180] · 6/9 | 1.9247× (+92.47%) · 1.9204 [1.9140, 1.9390] · 9/9 |
| DATAGRAM WALL | 166.9500 [165.1800, 169.6700] | 167.8100 [165.3300, 170.0100] | 244.1900 [240.3400, 255.4900] | 0.9949× (-0.51%) · 0.9991 [0.9883, 1.0088] · 4/9 | 1.4552× (+45.52%) · 1.4563 [1.4144, 1.5325] · 9/9 |
| DATAGRAM CPU | 165.8000 [164.0000, 168.5200] | 166.6200 [164.2200, 168.8400] | 243.0900 [239.1700, 254.2900] | 0.9951× (-0.49%) · 0.9987 [0.9896, 1.0087] · 4/9 | 1.4589× (+45.89%) · 1.4591 [1.4177, 1.5359] · 9/9 |
| 200 X WALL | 129.8100 [128.8100, 131.2700] | 126.7700 [125.9300, 128.4600] | 189.7300 [187.7100, 192.0000] | 1.0240× (+2.40%) · 1.0228 [1.0127, 1.0276] · 9/9 | 1.4966× (+49.66%) · 1.4940 [1.4807, 1.5138] · 9/9 |
| 200 X CPU | 128.5300 [127.6400, 130.0700] | 125.5200 [124.7600, 127.2000] | 188.6000 [186.4700, 190.7900] | 1.0240× (+2.40%) · 1.0240 [1.0126, 1.0282] · 9/9 | 1.5025× (+50.25%) · 1.5032 [1.4856, 1.5179] · 9/9 |
| 200 PQ WALL | 173.7200 [172.0900, 174.8700] | 166.4800 [165.2800, 168.1400] | 226.4500 [223.9300, 233.7600] | 1.0435× (+4.35%) · 1.0399 [1.0345, 1.0515] · 9/9 | 1.3602× (+36.02%) · 1.3596 [1.3450, 1.3928] · 9/9 |
| 200 PQ CPU | 172.4900 [170.8400, 173.7200] | 165.3200 [164.1300, 167.0100] | 225.2600 [222.6400, 232.4600] | 1.0434× (+4.34%) · 1.0402 [1.0347, 1.0521] · 9/9 | 1.3626× (+36.26%) · 1.3622 [1.3470, 1.3945] · 9/9 |
| Relay WALL | 208.9700 [205.3300, 217.0100] | 206.4700 [204.8700, 224.3300] | 294.3900 [291.8300, 309.8600] | 1.0121× (+1.21%) · 0.9966 [0.9516, 1.0200] · 3/9 | 1.4258× (+42.58%) · 1.4205 [1.3315, 1.4603] · 9/9 |
| Relay CPU | 207.8200 [204.0900, 215.8800] | 205.2800 [203.7500, 223.0500] | 293.0600 [290.6100, 308.7100] | 1.0124× (+1.24%) · 0.9962 [0.9521, 1.0203] · 3/9 | 1.4276× (+42.76%) · 1.4227 [1.3348, 1.4626] · 9/9 |
| Storage WALL | 441.2400 [432.5200, 462.4700] | 448.8600 [434.7600, 463.5800] | 481.7700 [476.0300, 495.1700] | 0.9830× (-1.70%) · 0.9893 [0.9486, 1.0351] · 4/9 | 1.0733× (+7.33%) · 1.0784 [1.0392, 1.1041] · 9/9 |
| Storage CPU | 87.4500 [86.7300, 92.1400] | 87.7900 [86.0600, 89.4300] | 122.8100 [120.5900, 123.5500] | 0.9961× (-0.39%) · 0.9973 [0.9710, 1.0455] · 4/9 | 1.3989× (+39.89%) · 1.3995 [1.3700, 1.4106] · 9/9 |

#### Peak RSS and stripped size

| MB | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 11.6654 [11.5343, 11.7965] | 11.6654 [11.5343, 11.7965] | 12.5829 [12.4518, 12.8451] | 1.0000× (+0.00%) · 1.0000 [0.9888, 1.0114] · 4/9 | 1.0787× (+7.87%) · 1.0787 [1.0556, 1.1011] · 9/9 |
| Upload PQ | 11.7965 [11.6654, 11.9276] | 11.6654 [11.5343, 11.9276] | 12.8451 [12.7099, 12.8451] | 1.0112× (+1.12%) · 1.0111 [0.9780, 1.0227] · 5/9 | 1.1011× (+10.11%) · 1.1011 [1.0769, 1.1136] · 9/9 |
| DATAGRAM | 5.8982 [5.7672, 6.0293] | 5.7672 [5.7672, 5.8982] | 7.8643 [7.7332, 7.9954] | 1.0227× (+2.27%) · 1.0227 [1.0000, 1.0455] · 6/9 | 1.3636× (+36.36%) · 1.3409 [1.3111, 1.3864] · 9/9 |
| 200 X | 5.1118 [4.9807, 5.2429] | 4.9807 [4.8497, 5.1118] | 7.2090 [7.0779, 7.3400] | 1.0263× (+2.63%) · 1.0256 [0.9744, 1.0541] · 5/9 | 1.4474× (+44.74%) · 1.4474 [1.3846, 1.4865] · 9/9 |
| 200 PQ | 5.1118 [4.9807, 5.2429] | 4.9807 [4.8497, 5.1118] | 7.4711 [7.3359, 7.6022] | 1.0263× (+2.63%) · 1.0256 [0.9744, 1.0541] · 5/9 | 1.5000× (+50.00%) · 1.5000 [1.4351, 1.5263] · 9/9 |
| Relay | 12.0586 [11.9276, 12.1897] | 12.0586 [11.9276, 12.1897] | 11.0100 [10.7479, 11.1411] | 1.0000× (+0.00%) · 1.0109 [0.9891, 1.0220] · 5/9 | 0.9130× (-8.70%) · 0.9130 [0.8913, 0.9239] · 0/9 |
| Storage | 9.0767 [8.8146, 9.2692] | 9.1382 [8.6835, 9.2692] | 8.6508 [8.3886, 8.7818] | 0.9933× (-0.67%) · 1.0009 [0.9514, 1.0524] · 5/9 | 0.9467× (-5.33%) · 0.9474 [0.9180, 0.9962] · 0/9 |
| Stripped KB | 2175.368 | 2175.368 | 7488.224 | 1.0000× (+0.00%) | 3.4423× (+244.23%) |

### AMD EPYC 9B45

Linux 6.6.159+, 48 logical CPUs. One-minute load went from 3.58 to 3.01,
`nr_throttled` stayed at zero and the RSS probe read 1,152 KiB.

For 200 PQ, Rust/A was 0.9764× and Rust/B reached 1.0217×. For 200 X the
lead grew from 1.0092× to 1.0161×. B beat Rust in all nine pairs for both.
B led on 6 of 13 phase medians. Upload X, DATAGRAM echoes, all three echo
and digest rows, relay and SQLite took longer than Rust. Rust's PQ upload
split between 28.016–28.101 ms (three rounds) and 58.956–59.472 ms (six),
so the large median advantage there varied by round. Relay trailed Rust on
both process clocks. Relay and storage used more peak memory than Rust.

#### Phase times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 30.0950 [29.8880, 30.5200] | 30.0760 [29.7570, 30.6120] | 28.4460 [28.1150, 59.6180] | 1.0006× (+0.06%) · 0.9990 [0.9822, 1.0256] · 4/9 | 0.9458× (-5.42%) · 0.9417 [0.9307, 1.9985] · 3/9 |
| Upload PQ | 30.1270 [29.6190, 30.6130] | 30.0100 [29.6400, 30.6660] | 59.1280 [28.0160, 59.4720] | 1.0039× (+0.39%) · 1.0014 [0.9838, 1.0123] · 5/9 | 1.9703× (+97.03%) · 1.9614 [0.9164, 1.9867] · 6/9 |
| 10,000 DATAGRAM echoes | 52.8610 [52.3590, 53.2020] | 52.6090 [52.2500, 53.3860] | 51.3980 [51.0240, 51.8340] | 1.0048× (+0.48%) · 1.0015 [0.9871, 1.0122] · 6/9 | 0.9770× (-2.30%) · 0.9760 [0.9635, 0.9920] · 0/9 |
| Echo + digest | 11.1070 [11.0590, 11.3160] | 11.1390 [11.0890, 11.2840] | 8.3930 [8.3640, 8.4490] | 0.9971× (-0.29%) · 0.9982 [0.9801, 1.0205] · 4/9 | 0.7535× (-24.65%) · 0.7554 [0.7426, 0.7589] · 0/9 |
| Digest | 9.4490 [9.4060, 9.4950] | 9.4560 [9.4230, 9.5010] | 7.0770 [7.0510, 7.1080] | 0.9993× (-0.07%) · 0.9993 [0.9900, 1.0044] · 4/9 | 0.7484× (-25.16%) · 0.7480 [0.7427, 0.7518] · 0/9 |
| Echo less digest | 1.6700 [1.6320, 1.8210] | 1.6750 [1.6360, 1.7830] | 1.3140 [1.3070, 1.3640] | 0.9970× (-0.30%) · 1.0158 [0.9271, 1.1131] · 5/9 | 0.7845× (-21.55%) · 0.7850 [0.7420, 0.8337] · 0/9 |
| 200 X | 41.5940 [41.3420, 42.1610] | 41.3110 [41.2320, 41.9570] | 41.9770 [41.7470, 42.6120] | 1.0069× (+0.69%) · 1.0070 [0.9913, 1.0214] · 8/9 | 1.0161× (+1.61%) · 1.0145 [1.0069, 1.0328] · 9/9 |
| 200 PQ | 54.8440 [54.6610, 55.1540] | 52.4130 [52.1090, 53.2190] | 53.5520 [53.3600, 53.7040] | 1.0464× (+4.64%) · 1.0431 [1.0305, 1.0573] · 9/9 | 1.0217× (+2.17%) · 1.0213 [1.0063, 1.0259] · 9/9 |
| Relay transfer | 57.9320 [57.6350, 58.8800] | 57.9300 [57.7820, 58.5210] | 56.6830 [56.1420, 57.2290] | 1.0000× (+0.00%) · 0.9996 [0.9874, 1.0163] · 4/9 | 0.9785× (-2.15%) · 0.9728 [0.9626, 0.9883] · 0/9 |
| Netwatch | 0.0828 [0.0707, 0.1066] | 0.0799 [0.0721, 0.1178] | 0.7149 [0.6094, 0.7734] | 1.0364× (+3.64%) · 1.0292 [0.8918, 1.1678] · 5/9 | 8.9504× (+795.04%) · 8.4655 [5.7385, 10.7330] · 9/9 |
| File operations | 297.1809 [283.9498, 316.3467] | 281.7337 [264.8709, 312.8512] | 292.0277 [277.4582, 322.7713] | 1.0548× (+5.48%) · 1.0129 [0.9499, 1.1568] · 7/9 | 1.0365× (+3.65%) · 1.0317 [0.9364, 1.0820] · 6/9 |
| SQLite | 19.0610 [17.0925, 21.0750] | 19.5956 [18.8958, 23.7747] | 18.9861 [17.2876, 22.3411] | 0.9727× (-2.73%) · 0.9443 [0.8179, 1.0517] · 1/9 | 0.9689× (-3.11%) · 0.9454 [0.8575, 1.0908] · 2/9 |
| Opus | 13.1278 [13.0617, 13.2532] | 13.1451 [13.1141, 13.2079] | 16.7716 [16.7614, 16.8348] | 0.9987× (-0.13%) · 0.9988 [0.9942, 1.0044] · 4/9 | 1.2759× (+27.59%) · 1.2757 [1.2698, 1.2815] · 9/9 |

#### Process times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X WALL | 33.7200 [33.2300, 34.3200] | 33.6000 [33.1100, 34.5100] | 53.2000 [52.6900, 84.6400] | 1.0036× (+0.36%) · 0.9952 [0.9696, 1.0356] · 4/9 | 1.5833× (+58.33%) · 1.5768 [1.5445, 2.5463] · 9/9 |
| Upload X CPU | 31.1600 [30.6600, 31.7800] | 31.0000 [30.5400, 31.8700] | 52.6900 [52.1700, 53.6700] | 1.0052× (+0.52%) · 0.9958 [0.9708, 1.0386] · 4/9 | 1.6997× (+69.97%) · 1.6922 [1.6586, 1.7533] · 9/9 |
| Upload PQ WALL | 33.7500 [33.0300, 34.5300] | 33.6200 [33.0600, 34.5100] | 84.1300 [52.7100, 84.5000] | 1.0039× (+0.39%) · 1.0006 [0.9797, 1.0119] · 5/9 | 2.5024× (+150.24%) · 2.4802 [1.5297, 2.5180] · 9/9 |
| Upload PQ CPU | 31.1100 [30.4700, 31.9500] | 31.1200 [30.4900, 31.9600] | 53.0900 [52.2300, 53.5100] | 0.9997× (-0.03%) · 0.9997 [0.9774, 1.0184] · 4/9 | 1.7060× (+70.60%) · 1.7079 [1.6374, 1.7237] · 9/9 |
| DATAGRAM WALL | 66.2600 [65.5700, 66.7200] | 65.9600 [65.5400, 66.7700] | 83.7700 [83.4700, 85.0100] | 1.0045× (+0.45%) · 0.9995 [0.9879, 1.0138] · 4/9 | 1.2700× (+27.00%) · 1.2700 [1.2576, 1.2917] · 9/9 |
| DATAGRAM CPU | 65.8200 [65.1200, 66.1100] | 65.4800 [65.0700, 66.3200] | 83.3100 [82.9300, 84.4900] | 1.0052× (+0.52%) · 0.9997 [0.9881, 1.0129] · 4/9 | 1.2723× (+27.23%) · 1.2723 [1.2587, 1.2945] · 9/9 |
| 200 X WALL | 47.9900 [47.6000, 48.6700] | 46.6400 [46.5000, 47.3700] | 69.3700 [69.0100, 70.4800] | 1.0289× (+2.89%) · 1.0292 [1.0131, 1.0411] · 9/9 | 1.4873× (+48.73%) · 1.4843 [1.4674, 1.5157] · 9/9 |
| 200 X CPU | 47.5100 [47.0800, 48.1200] | 46.0700 [45.9500, 46.8600] | 68.8300 [68.4800, 69.9700] | 1.0313× (+3.13%) · 1.0295 [1.0139, 1.0431] · 9/9 | 1.4940× (+49.40%) · 1.4910 [1.4731, 1.5227] · 9/9 |
| 200 PQ WALL | 61.4900 [61.1900, 62.0200] | 57.9700 [57.4600, 58.9200] | 81.1200 [81.0000, 81.6200] | 1.0607× (+6.07%) · 1.0588 [1.0421, 1.0755] · 9/9 | 1.3993× (+39.93%) · 1.4041 [1.3832, 1.4104] · 9/9 |
| 200 PQ CPU | 61.0100 [60.7100, 61.5300] | 57.4200 [56.9800, 58.3800] | 80.6200 [80.4700, 81.1100] | 1.0625× (+6.25%) · 1.0596 [1.0437, 1.0753] · 9/9 | 1.4040× (+40.40%) · 1.4075 [1.3868, 1.4122] · 9/9 |
| Relay WALL | 60.9200 [60.5800, 62.0200] | 60.9700 [60.7600, 61.8200] | 58.8200 [58.1000, 59.3400] | 0.9992× (-0.08%) · 0.9995 [0.9823, 1.0172] · 3/9 | 0.9647× (-3.53%) · 0.9584 [0.9478, 0.9739] · 0/9 |
| Relay CPU | 60.4400 [60.1000, 61.5500] | 60.5000 [60.2700, 61.3400] | 58.3800 [57.6500, 58.8700] | 0.9990× (-0.10%) · 0.9995 [0.9827, 1.0174] · 3/9 | 0.9650× (-3.50%) · 0.9579 [0.9476, 0.9737] · 0/9 |
| Storage WALL | 331.4000 [317.8800, 352.2600] | 315.6700 [299.2700, 348.2900] | 330.0100 [314.4600, 364.0700] | 1.0498× (+4.98%) · 1.0139 [0.9515, 1.1323] · 7/9 | 1.0454× (+4.54%) · 1.0453 [0.9532, 1.0791] · 6/9 |
| Storage CPU | 29.0800 [28.1100, 29.7000] | 28.8900 [28.3700, 29.0300] | 32.7000 [32.1000, 32.9600] | 1.0066× (+0.66%) · 1.0066 [0.9720, 1.0252] · 5/9 | 1.1319× (+13.19%) · 1.1302 [1.1169, 1.1526] · 9/9 |

#### Peak RSS and stripped size

| MB | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 11.8497 [11.4319, 11.8538] | 11.4565 [11.4033, 11.9194] | 12.9761 [12.5829, 12.9761] | 1.0343× (+3.43%) · 1.0343 [0.9942, 1.0392] · 6/9 | 1.1326× (+13.26%) · 1.1326 [1.0887, 1.1379] · 9/9 |
| Upload PQ | 11.8907 [11.4033, 12.0545] | 11.6654 [11.4033, 11.9603] | 12.9761 [12.9761, 12.9761] | 1.0193× (+1.93%) · 1.0193 [0.9669, 1.0424] · 6/9 | 1.1124× (+11.24%) · 1.1124 [1.0849, 1.1379] · 9/9 |
| DATAGRAM | 5.8982 [5.5050, 6.2915] | 5.8982 [5.8982, 5.8982] | 7.8643 [7.4711, 8.2575] | 1.0000× (+0.00%) · 1.0000 [0.9333, 1.0667] · 1/9 | 1.3333× (+33.33%) · 1.3333 [1.2667, 1.4000] · 9/9 |
| 200 X | 4.7186 [4.7186, 5.1118] | 4.7186 [4.7186, 4.7186] | 7.4711 [7.4711, 7.4711] | 1.0000× (+0.00%) · 1.0000 [1.0000, 1.0833] · 2/9 | 1.5833× (+58.33%) · 1.5833 [1.5833, 1.5833] · 9/9 |
| 200 PQ | 4.7186 [4.3254, 5.1118] | 4.7186 [4.7186, 4.7186] | 7.4711 [7.4711, 7.8643] | 1.0000× (+0.00%) · 1.0000 [0.9167, 1.0833] · 1/9 | 1.5833× (+58.33%) · 1.5833 [1.5833, 1.6667] · 9/9 |
| Relay | 11.7965 [11.4033, 11.7965] | 11.7965 [11.4033, 11.7965] | 10.6168 [10.6168, 11.0100] | 1.0000× (+0.00%) · 1.0000 [0.9667, 1.0345] · 2/9 | 0.9000× (-10.00%) · 0.9310 [0.9000, 0.9333] · 0/9 |
| Storage | 9.0440 [8.2575, 9.0440] | 9.0440 [9.0440, 9.0440] | 8.2575 [7.8643, 8.6508] | 1.0000× (+0.00%) · 1.0000 [0.9130, 1.0000] · 0/9 | 0.9130× (-8.70%) · 0.9130 [0.8696, 0.9565] · 0/9 |
| Stripped KB | 2175.368 | 2175.368 | 7488.224 | 1.0000× (+0.00%) | 3.4423× (+244.23%) |

### Reproduction

Build A from `add93c5b` and B from this revision with their own lockfiles and
the same compiler. Use `build.sh` for Rust and the corpus. From this directory run

```sh
set -- --impl "A=$A" --impl "B=$B" --impl "rust=$RUST"
python3 interop.py "$@"
python3 bench_compare.py "$@" --corpus "$CORPUS" --warmup 1 --rounds 9 --json-out bench.json
```

For the memory ranges and paired wins we also saved each round's `rss_bytes`
alongside `rounds_wall_ms` in a temporary copy of the runner. The stock JSON
reports median and maximum RSS. Process clocks include startup and different
RNG initialization costs. Storage includes fsync waits, Rust's Tokio startup
and different Opus decoders (system libopus and opus-rs).

## Historical measurements before the dependency update

A is [`ad262fee`](https://github.com/AFK-surf/pion-native/commit/ad262fee447332e33a7cc690b497ed9cd941a67f)
with `pionc` `4dead7c2780eacdf6dbba65759176e81909e1d0f`, `quic` 0.3.13 and `iroh_endpoint` 0.3.6.
B0 updates `pionc` to `1c9c44f7d3a92360c327e982129c0a49d164cedf`, `quic` to 0.3.14
and `iroh_endpoint` to 0.3.7. Both tags resolve to `a4ca5429d17b99801ab8e17ad3ec7e0c88be1dca`.
B1 adds one reusable `quic::OutputBatch` per endpoint. It drains packets with their path
and ECN metadata, then connection events, then server endpoint events after each
`ingest_into` and `poll_into`. The send window and verification rules are unchanged.
A/B0 measures the three updates together. B0/B1 isolates batch reuse.

### Xeon

Linux 6.6.159+ x86_64, Intel(R) Xeon(R) CPU @ 2.20GHz, 12 logical CPUs.
The Pion builds used published Linux x86-64 toolchains with `--release` and GNU ld 2.44.
Rust used rustc 1.100.1, `--release --locked`, fat LTO and GNU ld 2.42.
The test host used SQLite 3.45.1, libzstd 1.5.5 and libopus 1.4.
One-minute load averages were 1.71 before and 1.81 after.
The cgroup recorded zero throttled periods before and after the run.
The RSS probe (`/bin/true`) measured 1,152 KiB.

All 32 server/client/group combinations passed. Each workload ran once to warm up,
then nine times, alternating A, B0, B1, Rust with the reverse order. All 280 runs
matched stdout within each workload. X means X25519 and PQ means X25519MLKEM768.
Times in ms show median [min, nearest-rank P95]. With nine rounds P95 is the maximum.
Each ratio shows the ratio of medians (change from 1), the paired median [min, P95]
and wins for the denominator. Ratios above 1 favor the denominator.
Process wall and CPU use the 0.01 ms round readings. A range spanning 1 is marginal.

**B1 is retained.** For 10,000 DATAGRAM echoes the median fell from 118.736 ms
(B0) to 116.779 ms (B1). The paired B0/B1 median was 1.0167× (+1.67%),
with eight wins out of nine and a range of 0.9931–1.0362×. That clears the
selection rule of 1% and seven wins. Both upload phases also cleared the
1.35× threshold against Rust in every pair. PQ upload was marginal against
B0 (ratio of medians 0.9957×, paired median 1.0022×).

DATAGRAM was the weakest of the five steady-state phases against Rust.
Rust/B1 was 1.0312× by medians and 1.0213× paired [1.0030, 1.0632], nine wins.
All five stayed above parity in every pair on this host. The isolated echo
and SQLite had higher median throughput than Rust but crossed parity by round.
B1 had lower median wall and CPU times than Rust on all seven workloads.
Relay setup and handshake took longer than Rust's, and both relay and storage
had higher median peak RSS.

Against A, B1 took longer on PQ handshakes, relay transfer, netwatch, file
operations and SQLite by median time. PQ upload and both handshake workloads
had higher median wall times, as did storage. Relay wall time tied at 207.66 ms. Storage used more peak memory
by median, DATAGRAM used less and five medians tied. Stripped size was unchanged.
No DATAGRAMs were resent. Upload and relay compressed to 967,499 and 2,010,425
bytes in Pion and 965,527 and 2,009,395 bytes in Rust.

### Phase times

| ms | A | B1 | Rust | A/B1 · paired · wins | Rust/B1 · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 101.1240 [99.5100, 102.7820] | 99.1120 [98.8780, 104.1570] | 147.4310 [144.3930, 148.3650] | 1.0203× (+2.03%) · 1.0186 [0.9554, 1.0370] · 8/9 | 1.4875× (+48.75%) · 1.4808 [1.4231, 1.4957] · 9/9 |
| Upload PQ | 101.3530 [98.4310, 103.2860] | 101.2890 [98.3440, 103.2830] | 146.9080 [144.3390, 148.8170] | 1.0006× (+0.06%) · 1.0073 [0.9562, 1.0440] · 5/9 | 1.4504× (+45.04%) · 1.4397 [1.4202, 1.4945] · 9/9 |
| 10,000 DATAGRAM echoes | 122.4400 [120.6200, 123.6000] | 116.7790 [115.7430, 118.2820] | 120.4230 [117.1290, 123.3790] | 1.0485× (+4.85%) · 1.0457 [1.0338, 1.0679] · 9/9 | 1.0312× (+3.12%) · 1.0213 [1.0030, 1.0632] · 9/9 |
| Echo + digest | 43.5160 [42.9650, 44.4920] | 43.0460 [42.7240, 43.6580] | 66.6670 [66.5710, 67.2780] | 1.0109× (+1.09%) · 1.0133 [0.9956, 1.0379] · 7/9 | 1.5487× (+54.87%) · 1.5529 [1.5270, 1.5590] · 9/9 |
| Digest | 38.1160 [37.9510, 38.9560] | 38.0890 [37.9670, 38.3090] | 61.4920 [61.3800, 61.7020] | 1.0007× (+0.07%) · 1.0017 [0.9913, 1.0240] · 5/9 | 1.6144× (+61.44%) · 1.6139 [1.6052, 1.6199] · 9/9 |
| Echo less digest | 5.3950 [5.0080, 5.7970] | 4.8250 [4.7570, 5.3490] | 5.1750 [5.0970, 5.6700] | 1.1181× (+11.81%) · 1.0920 [1.0264, 1.1474] · 9/9 | 1.0725× (+7.25%) · 1.0765 [0.9675, 1.1367] · 8/9 |
| 200 X handshakes | 110.0870 [109.0690, 112.3280] | 109.9920 [109.2660, 114.2680] | 121.1860 [120.4550, 123.8070] | 1.0009× (+0.09%) · 0.9970 [0.9552, 1.0086] · 3/9 | 1.1018× (+10.18%) · 1.0978 [1.0599, 1.1302] · 9/9 |
| 200 PQ handshakes | 151.0210 [150.6770, 151.9010] | 151.1120 [150.2440, 152.9510] | 157.6580 [155.7440, 161.1740] | 0.9994× (-0.06%) · 1.0044 [0.9861, 1.0089] · 5/9 | 1.0433× (+4.33%) · 1.0433 [1.0336, 1.0665] · 9/9 |
| Relay transfer | 199.8270 [196.4410, 209.9790] | 199.9960 [197.4850, 212.9380] | 294.4190 [289.0330, 303.9540] | 0.9992× (-0.08%) · 0.9915 [0.9363, 1.0633] · 4/9 | 1.4721× (+47.21%) · 1.4671 [1.3952, 1.4809] · 9/9 |
| Netwatch | 0.1577 [0.1460, 0.2009] | 0.1633 [0.1425, 0.1836] | 1.5062 [1.4700, 1.6112] | 0.9654× (-3.46%) · 0.9722 [0.8652, 1.3199] · 3/9 | 9.2213× (+822.13%) · 9.4281 [8.1509, 11.2481] · 9/9 |
| File operations | 358.1217 [340.4670, 378.8779] | 361.7424 [336.1461, 377.0316] | 372.6490 [365.5587, 386.4070] | 0.9900× (-1.00%) · 0.9890 [0.9323, 1.0769] · 4/9 | 1.0302× (+3.02%) · 1.0473 [1.0024, 1.0958] · 9/9 |
| SQLite | 30.1074 [29.1105, 30.8223] | 30.1810 [28.5249, 31.3737] | 30.5625 [29.3566, 32.9791] | 0.9976× (-0.24%) · 1.0006 [0.9665, 1.0312] · 5/9 | 1.0126× (+1.26%) · 1.0245 [0.9645, 1.1151] · 6/9 |
| Opus | 34.5722 [34.3689, 34.9689] | 34.4916 [34.3911, 35.1116] | 59.3123 [59.2079, 59.6716] | 1.0023× (+0.23%) · 1.0004 [0.9876, 1.0081] · 5/9 | 1.7196× (+71.96%) · 1.7182 [1.6995, 1.7270] · 9/9 |

### Size and peak memory

Peak RSS in decimal MB, median / maximum. Size in bytes after stripping.

| Workload | A | B0 | B1 | rust |
| --- | --- | --- | --- | --- |
| Upload X | 11.665408 / 11.796480 | 11.665408 / 11.796480 | 11.665408 / 11.796480 | 12.582912 / 12.713984 |
| Upload PQ | 11.665408 / 11.796480 | 11.665408 / 11.927552 | 11.665408 / 11.796480 | 12.713984 / 12.845056 |
| DATAGRAM | 5.898240 / 6.029312 | 5.898240 / 6.029312 | 5.767168 / 6.029312 | 7.864320 / 7.995392 |
| 200 X | 5.111808 / 5.111808 | 5.111808 / 5.242880 | 5.111808 / 5.242880 | 7.340032 / 7.471104 |
| 200 PQ | 5.111808 / 5.242880 | 5.111808 / 5.111808 | 5.111808 / 5.242880 | 7.471104 / 7.602176 |
| Relay | 12.058624 / 12.189696 | 12.058624 / 12.189696 | 12.058624 / 12.189696 | 10.878976 / 11.010048 |
| Storage | 9.003008 / 9.400320 | 9.142272 / 9.404416 | 9.015296 / 9.269248 | 8.912896 / 9.175040 |
| Stripped | 2172688 | 2172688 | 2172688 | 7488224 |


### Reproduction

Use `build.sh` for the Rust executable and corpus. Build the three Pion variants with
their matching lockfiles and compilers. For B0, use B1's source tree with
`pion/src/quic_e2e.pion` from `ad262fee`. From this directory, with executable paths in
`A`, `B0`, `B1`, `RUST` and the corpus path in `CORPUS`, run

```sh
set -- --impl "A=$A" --impl "B0=$B0" --impl "B1=$B1" --impl "rust=$RUST"
python3 interop.py "$@"
python3 bench_compare.py "$@" --corpus "$CORPUS" --warmup 1 --rounds 9 --json-out bench.json
```

- Setup includes different RNG initialization paths. Rust uses CPU jitter and
  Pion uses a deterministic counter. Both endpoints do full handshakes.
- Upload includes zstd compression, transfer, decompression and digest verification.
  The 256 KiB echo clock includes the preceding 10 MB DATAGRAM digest.
  Subtracting `digest_us` from `echo_us` within each round isolates the stream.
- Storage includes fsync waits, a Tokio runtime start on the Rust netwatch path
  and different Opus decoders (system libopus vs opus-rs). PCM hashes can differ.

### Process and phase times

| ms | A | B1 | Rust | A/B1 · paired · wins | Rust/B1 · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X WALL | 109.5700 [108.0700, 111.2900] | 108.2900 [107.3900, 113.3000] | 205.7500 [202.4000, 207.3700] | 1.0118× (+1.18%) · 1.0178 [0.9538, 1.0290] · 7/9 | 1.9000× (+90.00%) · 1.8920 [1.8303, 1.9159] · 9/9 |
| Upload X CPU | 105.3100 [102.6900, 106.6200] | 103.7000 [102.3400, 107.9000] | 204.6100 [201.2200, 206.2300] | 1.0155× (+1.55%) · 1.0168 [0.9517, 1.0339] · 7/9 | 1.9731× (+97.31%) · 1.9664 [1.9106, 1.9852] · 9/9 |
| Upload PQ WALL | 110.4600 [107.4100, 112.1700] | 110.5700 [106.9200, 112.5700] | 205.2300 [203.0400, 211.6300] | 0.9990× (-0.10%) · 1.0028 [0.9571, 1.0374] · 5/9 | 1.8561× (+85.61%) · 1.8858 [1.8222, 1.9130] · 9/9 |
| Upload PQ CPU | 105.0900 [103.1200, 106.9000] | 105.2100 [102.6100, 107.2400] | 204.0500 [201.8800, 210.4400] | 0.9989× (-0.11%) · 1.0126 [0.9649, 1.0296] · 5/9 | 1.9395× (+93.95%) · 1.9677 [1.9025, 2.0005] · 9/9 |
| DATAGRAM WALL | 170.7200 [168.5500, 171.7300] | 164.4900 [163.2300, 166.3600] | 242.7900 [239.7100, 249.1400] | 1.0379× (+3.79%) · 1.0327 [1.0224, 1.0501] · 9/9 | 1.4760× (+47.60%) · 1.4686 [1.4476, 1.5146] · 9/9 |
| DATAGRAM CPU | 169.6200 [167.4300, 170.5800] | 163.4000 [162.0700, 165.1900] | 241.6200 [238.4600, 247.5700] | 1.0381× (+3.81%) · 1.0333 [1.0227, 1.0508] · 9/9 | 1.4787× (+47.87%) · 1.4719 [1.4508, 1.5173] · 9/9 |
| 200 X WALL | 129.3500 [127.8600, 131.8700] | 129.4100 [128.1900, 134.7100] | 189.0900 [187.5200, 192.5100] | 0.9995× (-0.05%) · 0.9938 [0.9498, 1.0088] · 2/9 | 1.4612× (+46.12%) · 1.4544 [1.3974, 1.4925] · 9/9 |
| 200 X CPU | 128.2200 [126.7700, 130.7800] | 128.1600 [127.0800, 133.5600] | 187.9700 [186.4600, 191.3200] | 1.0005× (+0.05%) · 0.9944 [0.9497, 1.0091] · 2/9 | 1.4667× (+46.67%) · 1.4583 [1.4009, 1.4971] · 9/9 |
| 200 PQ WALL | 171.4600 [171.0600, 172.7500] | 171.8400 [170.7600, 174.2400] | 226.9800 [224.1600, 231.2200] | 0.9978× (-0.22%) · 1.0036 [0.9829, 1.0106] · 5/9 | 1.3209× (+32.09%) · 1.3172 [1.3076, 1.3439] · 9/9 |
| 200 PQ CPU | 170.3200 [169.9700, 171.5400] | 170.7300 [169.6300, 173.1100] | 225.9000 [223.0400, 230.0400] | 0.9976× (-0.24%) · 1.0039 [0.9833, 1.0102] · 5/9 | 1.3231× (+32.31%) · 1.3190 [1.3095, 1.3456] · 9/9 |
| Relay WALL | 207.6600 [204.3100, 217.6400] | 207.6600 [205.5800, 220.6400] | 299.6400 [294.2900, 309.2800] | 1.0000× (+0.00%) · 0.9924 [0.9374, 1.0587] · 3/9 | 1.4429× (+44.29%) · 1.4364 [1.3684, 1.4514] · 9/9 |
| Relay CPU | 206.5200 [203.1500, 216.5400] | 206.5600 [204.4400, 219.5300] | 298.4000 [293.1500, 308.0900] | 0.9998× (-0.02%) · 0.9916 [0.9367, 1.0592] · 3/9 | 1.4446× (+44.46%) · 1.4384 [1.3704, 1.4533] · 9/9 |
| Storage WALL | 426.6300 [408.4800, 448.0300] | 430.0800 [403.1500, 446.5600] | 466.2300 [461.0100, 483.3400] | 0.9920× (-0.80%) · 0.9922 [0.9424, 1.0656] · 4/9 | 1.0841× (+8.41%) · 1.1019 [1.0575, 1.1513] · 9/9 |
| Storage CPU | 86.3200 [84.2100, 87.6600] | 86.9200 [84.9900, 90.6300] | 122.5200 [120.0900, 124.8400] | 0.9931× (-0.69%) · 0.9897 [0.9652, 1.0314] · 3/9 | 1.4096× (+40.96%) · 1.4054 [1.3775, 1.4499] · 9/9 |
| Upload X setup | 4.0600 [4.0030, 4.1140] | 4.3450 [4.0590, 4.4750] | 53.7970 [53.4310, 54.8540] | 0.9344× (-6.56%) · 0.9328 [0.8945, 1.0030] · 1/9 | 12.3814× (+1138.14%) · 12.3560 [11.9399, 13.2850] · 9/9 |
| Upload X handshake | 0.7650 [0.7530, 0.8500] | 0.7830 [0.7500, 0.8550] | 1.0710 [1.0200, 1.1550] | 0.9770× (-2.30%) · 0.9909 [0.9204, 1.0331] · 2/9 | 1.3678× (+36.78%) · 1.3536 [1.2766, 1.4874] · 9/9 |
| Upload PQ setup | 4.0910 [4.0250, 4.2370] | 4.4430 [3.9710, 4.6650] | 54.0360 [53.4020, 59.6810] | 0.9208× (-7.92%) · 0.9302 [0.9067, 1.0136] · 1/9 | 12.1621× (+1116.21%) · 12.2988 [11.4671, 13.4936] · 9/9 |
| Upload PQ handshake | 1.0420 [1.0130, 1.1290] | 1.0710 [0.9950, 1.1060] | 1.3410 [1.2390, 1.4290] | 0.9729× (-2.71%) · 0.9728 [0.9391, 1.0208] · 3/9 | 1.2521× (+25.21%) · 1.2451 [1.1346, 1.3519] · 9/9 |
| DATAGRAM setup | 0.2470 [0.2180, 0.2770] | 0.2590 [0.2170, 0.2890] | 51.5550 [51.1980, 52.0160] | 0.9537× (-4.63%) · 0.9585 [0.8417, 1.1004] · 3/9 | 199.0541× (+19805.41%) · 199.0541 [179.9862, 235.9355] · 9/9 |
| DATAGRAM handshake | 0.7660 [0.7400, 0.7950] | 0.7700 [0.7450, 0.8690] | 1.0930 [0.9960, 3.1900] | 0.9948× (-0.52%) · 0.9791 [0.8516, 1.0282] · 4/9 | 1.4195× (+41.95%) · 1.3770 [1.2992, 4.0329] · 9/9 |
| 200 X setup | 0.0550 [0.0530, 0.0700] | 0.0550 [0.0520, 0.0680] | 51.2450 [51.0340, 52.0520] | 1.0000× (+0.00%) · 1.0000 [0.8088, 1.3208] · 3/9 | 931.7273× (+93072.73%) · 931.7273 [754.7059, 982.6731] · 9/9 |
| 200 PQ setup | 0.0550 [0.0480, 0.0580] | 0.0570 [0.0530, 0.0670] | 51.4820 [51.1530, 51.8300] | 0.9649× (-3.51%) · 0.9821 [0.7164, 1.0545] · 1/9 | 903.1930× (+90219.30%) · 909.2982 [764.7910, 973.7925] · 9/9 |
| Relay setup | 3.9050 [3.7370, 4.0970] | 4.2260 [3.9630, 4.4000] | 2.2200 [2.0800, 2.2450] | 0.9240× (-7.60%) · 0.9293 [0.8881, 0.9657] · 0/9 | 0.5253× (-47.47%) · 0.5256 [0.4727, 0.5578] · 0/9 |
| Relay handshake | 0.0810 [0.0770, 0.1070] | 0.0940 [0.0760, 0.1080] | 0.0830 [0.0780, 0.0870] | 0.8617× (-13.83%) · 0.8617 [0.7549, 1.1707] · 3/9 | 0.8830× (-11.70%) · 0.8830 [0.7222, 1.1447] · 2/9 |

### Batch comparison across workloads

| ms | B0 | B1 | Rust | B0/B1 · paired · wins | Rust/B1 · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 100.3370 [99.8480, 102.4270] | 99.1120 [98.8780, 104.1570] | 147.4310 [144.3930, 148.3650] | 1.0124× (+1.24%) · 1.0104 [0.9834, 1.0247] · 7/9 | 1.4875× (+48.75%) · 1.4808 [1.4231, 1.4957] · 9/9 |
| Upload PQ | 100.8520 [99.9200, 104.7860] | 101.2890 [98.3440, 103.2830] | 146.9080 [144.3390, 148.8170] | 0.9957× (-0.43%) · 1.0022 [0.9739, 1.0638] · 5/9 | 1.4504× (+45.04%) · 1.4397 [1.4202, 1.4945] · 9/9 |
| 10,000 DATAGRAM echoes | 118.7360 [117.1890, 121.7410] | 116.7790 [115.7430, 118.2820] | 120.4230 [117.1290, 123.3790] | 1.0168× (+1.68%) · 1.0167 [0.9931, 1.0362] · 8/9 | 1.0312× (+3.12%) · 1.0213 [1.0030, 1.0632] · 9/9 |
| Echo + digest | 43.0200 [42.7630, 45.1260] | 43.0460 [42.7240, 43.6580] | 66.6670 [66.5710, 67.2780] | 0.9994× (-0.06%) · 1.0036 [0.9831, 1.0527] · 5/9 | 1.5487× (+54.87%) · 1.5529 [1.5270, 1.5590] · 9/9 |
| Digest | 38.1290 [37.9520, 40.0230] | 38.0890 [37.9670, 38.3090] | 61.4920 [61.3800, 61.7020] | 1.0011× (+0.11%) · 1.0009 [0.9953, 1.0513] · 5/9 | 1.6144× (+61.44%) · 1.6139 [1.6052, 1.6199] · 9/9 |
| Echo less digest | 4.9930 [4.7900, 5.3210] | 4.8250 [4.7570, 5.3490] | 5.1750 [5.0970, 5.6700] | 1.0348× (+3.48%) · 1.0010 [0.8955, 1.1053] · 5/9 | 1.0725× (+7.25%) · 1.0765 [0.9675, 1.1367] · 8/9 |
| 200 X handshakes | 109.6890 [109.5450, 111.8240] | 109.9920 [109.2660, 114.2680] | 121.1860 [120.4550, 123.8070] | 0.9972× (-0.28%) · 0.9959 [0.9598, 1.0186] · 2/9 | 1.1018× (+10.18%) · 1.0978 [1.0599, 1.1302] · 9/9 |
| 200 PQ handshakes | 151.2580 [150.4440, 152.5310] | 151.1120 [150.2440, 152.9510] | 157.6580 [155.7440, 161.1740] | 1.0010× (+0.10%) · 1.0012 [0.9836, 1.0152] · 6/9 | 1.0433× (+4.33%) · 1.0433 [1.0336, 1.0665] · 9/9 |
| Relay transfer | 199.6600 [195.7000, 205.4210] | 199.9960 [197.4850, 212.9380] | 294.4190 [289.0330, 303.9540] | 0.9983× (-0.17%) · 0.9827 [0.9234, 1.0367] · 4/9 | 1.4721× (+47.21%) · 1.4671 [1.3952, 1.4809] · 9/9 |
| Netwatch | 0.1679 [0.1424, 0.1848] | 0.1633 [0.1425, 0.1836] | 1.5062 [1.4700, 1.6112] | 1.0280× (+2.80%) · 0.9352 [0.8256, 1.2348] · 4/9 | 9.2213× (+822.13%) · 9.4281 [8.1509, 11.2481] · 9/9 |
| File operations | 354.9790 [346.4856, 370.6296] | 361.7424 [336.1461, 377.0316] | 372.6490 [365.5587, 386.4070] | 0.9813× (-1.87%) · 0.9921 [0.9491, 1.0647] · 3/9 | 1.0302× (+3.02%) · 1.0473 [1.0024, 1.0958] · 9/9 |
| SQLite | 29.5069 [27.4263, 30.6313] | 30.1810 [28.5249, 31.3737] | 30.5625 [29.3566, 32.9791] | 0.9777× (-2.23%) · 0.9803 [0.9087, 1.0457] · 3/9 | 1.0126× (+1.26%) · 1.0245 [0.9645, 1.1151] · 6/9 |
| Opus | 34.4813 [34.2904, 34.9978] | 34.4916 [34.3911, 35.1116] | 59.3123 [59.2079, 59.6716] | 0.9997× (-0.03%) · 0.9968 [0.9867, 1.0097] · 3/9 | 1.7196× (+71.96%) · 1.7182 [1.6995, 1.7270] · 9/9 |
| Upload X WALL | 109.2600 [108.6700, 111.5500] | 108.2900 [107.3900, 113.3000] | 205.7500 [202.4000, 207.3700] | 1.0090× (+0.90%) · 1.0079 [0.9846, 1.0231] · 7/9 | 1.9000× (+90.00%) · 1.8920 [1.8303, 1.9159] · 9/9 |
| Upload X CPU | 104.5900 [103.8800, 107.1900] | 103.7000 [102.3400, 107.9000] | 204.6100 [201.2200, 206.2300] | 1.0086× (+0.86%) · 1.0080 [0.9934, 1.0248] · 7/9 | 1.9731× (+97.31%) · 1.9664 [1.9106, 1.9852] · 9/9 |
| Upload PQ WALL | 109.8400 [108.9900, 115.7400] | 110.5700 [106.9200, 112.5700] | 205.2300 [203.0400, 211.6300] | 0.9934× (-0.66%) · 1.0001 [0.9737, 1.0750] · 5/9 | 1.8561× (+85.61%) · 1.8858 [1.8222, 1.9130] · 9/9 |
| Upload PQ CPU | 105.1200 [104.0700, 110.3600] | 105.2100 [102.6100, 107.2400] | 204.0500 [201.8800, 210.4400] | 0.9991× (-0.09%) · 1.0014 [0.9774, 1.0680] · 5/9 | 1.9395× (+93.95%) · 1.9677 [1.9025, 2.0005] · 9/9 |
| DATAGRAM WALL | 166.4000 [164.8300, 169.3900] | 164.4900 [163.2300, 166.3600] | 242.7900 [239.7100, 249.1400] | 1.0116× (+1.16%) · 1.0112 [0.9928, 1.0294] · 8/9 | 1.4760× (+47.60%) · 1.4686 [1.4476, 1.5146] · 9/9 |
| DATAGRAM CPU | 165.1800 [163.6300, 168.3500] | 163.4000 [162.0700, 165.1900] | 241.6200 [238.4600, 247.5700] | 1.0109× (+1.09%) · 1.0111 [0.9929, 1.0286] · 8/9 | 1.4787× (+47.87%) · 1.4719 [1.4508, 1.5173] · 9/9 |
| 200 X WALL | 128.9000 [128.5800, 131.8600] | 129.4100 [128.1900, 134.7100] | 189.0900 [187.5200, 192.5100] | 0.9961× (-0.39%) · 0.9968 [0.9575, 1.0208] · 3/9 | 1.4612× (+46.12%) · 1.4544 [1.3974, 1.4925] · 9/9 |
| 200 X CPU | 127.7600 [127.3900, 130.5900] | 128.1600 [127.0800, 133.5600] | 187.9700 [186.4600, 191.3200] | 0.9969× (-0.31%) · 0.9962 [0.9566, 1.0212] · 3/9 | 1.4667× (+46.67%) · 1.4583 [1.4009, 1.4971] · 9/9 |
| 200 PQ WALL | 171.8600 [171.0300, 173.7600] | 171.8400 [170.7600, 174.2400] | 226.9800 [224.1600, 231.2200] | 1.0001× (+0.01%) · 1.0005 [0.9848, 1.0176] · 5/9 | 1.3209× (+32.09%) · 1.3172 [1.3076, 1.3439] · 9/9 |
| 200 PQ CPU | 170.7300 [169.9400, 172.6500] | 170.7300 [169.6300, 173.1100] | 225.9000 [223.0400, 230.0400] | 1.0000× (+0.00%) · 1.0008 [0.9851, 1.0177] · 5/9 | 1.3231× (+32.31%) · 1.3190 [1.3095, 1.3456] · 9/9 |
| Relay WALL | 207.5600 [203.7100, 213.5100] | 207.6600 [205.5800, 220.6400] | 299.6400 [294.2900, 309.2800] | 0.9995× (-0.05%) · 0.9832 [0.9265, 1.0364] · 4/9 | 1.4429× (+44.29%) · 1.4364 [1.3684, 1.4514] · 9/9 |
| Relay CPU | 206.4900 [202.5600, 212.4100] | 206.5600 [204.4400, 219.5300] | 298.4000 [293.1500, 308.0900] | 0.9997× (-0.03%) · 0.9833 [0.9259, 1.0367] · 4/9 | 1.4446× (+44.46%) · 1.4384 [1.3704, 1.4533] · 9/9 |
| Storage WALL | 422.2800 [411.8200, 438.9400] | 430.0800 [403.1500, 446.5600] | 466.2300 [461.0100, 483.3400] | 0.9819× (-1.81%) · 0.9915 [0.9540, 1.0534] · 3/9 | 1.0841× (+8.41%) · 1.1019 [1.0575, 1.1513] · 9/9 |
| Storage CPU | 86.5700 [83.9700, 89.5100] | 86.9200 [84.9900, 90.6300] | 122.5200 [120.0900, 124.8400] | 0.9960× (-0.40%) · 0.9930 [0.9723, 1.0403] · 3/9 | 1.4096× (+40.96%) · 1.4054 [1.3775, 1.4499] · 9/9 |
| Upload X setup | 4.3650 [4.2940, 4.4700] | 4.3450 [4.0590, 4.4750] | 53.7970 [53.4310, 54.8540] | 1.0046× (+0.46%) · 1.0000 [0.9803, 1.0595] · 4/9 | 12.3814× (+1138.14%) · 12.3560 [11.9399, 13.2850] · 9/9 |
| Upload X handshake | 0.8130 [0.7750, 0.8370] | 0.7830 [0.7500, 0.8550] | 1.0710 [1.0200, 1.1550] | 1.0383× (+3.83%) · 1.0235 [0.9204, 1.1013] · 6/9 | 1.3678× (+36.78%) · 1.3536 [1.2766, 1.4874] · 9/9 |
| Upload PQ setup | 4.3300 [4.2490, 6.1030] | 4.4430 [3.9710, 4.6650] | 54.0360 [53.4020, 59.6810] | 0.9746× (-2.54%) · 0.9829 [0.9282, 1.4206] · 4/9 | 12.1621× (+1116.21%) · 12.2988 [11.4671, 13.4936] · 9/9 |
| Upload PQ handshake | 1.0230 [1.0000, 1.1200] | 1.0710 [0.9950, 1.1060] | 1.3410 [1.2390, 1.4290] | 0.9552× (-4.48%) · 0.9568 [0.9159, 1.0458] · 3/9 | 1.2521× (+25.21%) · 1.2451 [1.1346, 1.3519] · 9/9 |
| DATAGRAM setup | 0.2370 [0.2070, 0.2610] | 0.2590 [0.2170, 0.2890] | 51.5550 [51.1980, 52.0160] | 0.9151× (-8.49%) · 0.9390 [0.8086, 1.1397] · 2/9 | 199.0541× (+19805.41%) · 199.0541 [179.9862, 235.9355] · 9/9 |
| DATAGRAM handshake | 0.7690 [0.7440, 0.8100] | 0.7700 [0.7450, 0.8690] | 1.0930 [0.9960, 3.1900] | 0.9987× (-0.13%) · 1.0026 [0.8562, 1.0519] · 5/9 | 1.4195× (+41.95%) · 1.3770 [1.2992, 4.0329] · 9/9 |
| 200 X setup | 0.0560 [0.0530, 0.0690] | 0.0550 [0.0520, 0.0680] | 51.2450 [51.0340, 52.0520] | 1.0182× (+1.82%) · 1.0385 [0.7941, 1.2545] · 6/9 | 931.7273× (+93072.73%) · 931.7273 [754.7059, 982.6731] · 9/9 |
| 200 PQ setup | 0.0550 [0.0510, 0.0700] | 0.0570 [0.0530, 0.0670] | 51.4820 [51.1530, 51.8300] | 0.9649× (-3.51%) · 0.9649 [0.7612, 1.1111] · 4/9 | 903.1930× (+90219.30%) · 909.2982 [764.7910, 973.7925] · 9/9 |
| Relay setup | 4.2040 [4.0700, 4.3050] | 4.2260 [3.9630, 4.4000] | 2.2200 [2.0800, 2.2450] | 0.9948× (-0.52%) · 1.0005 [0.9498, 1.0689] · 5/9 | 0.5253× (-47.47%) · 0.5256 [0.4727, 0.5578] · 0/9 |
| Relay handshake | 0.0880 [0.0820, 0.1000] | 0.0940 [0.0760, 0.1080] | 0.0830 [0.0780, 0.0870] | 0.9362× (-6.38%) · 0.9032 [0.8056, 1.3158] · 3/9 | 0.8830× (-11.70%) · 0.8830 [0.7222, 1.1447] · 2/9 |

### DATAGRAM echoes by round

| Round (ms) | A | B0 | B1 | rust | B0/B1 | Rust/B1 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 120.620 | 120.247 | 116.045 | 123.138 | 1.0362 | 1.0611 |
| 2 | 123.288 | 119.365 | 116.730 | 121.740 | 1.0226 | 1.0429 |
| 3 | 121.592 | 118.736 | 117.501 | 120.006 | 1.0105 | 1.0213 |
| 4 | 122.440 | 117.702 | 117.092 | 119.123 | 1.0052 | 1.0173 |
| 5 | 122.192 | 117.376 | 118.193 | 118.878 | 0.9931 | 1.0058 |
| 6 | 123.600 | 118.829 | 115.743 | 120.918 | 1.0267 | 1.0447 |
| 7 | 122.691 | 121.741 | 118.282 | 120.423 | 1.0292 | 1.0181 |
| 8 | 121.533 | 117.189 | 116.045 | 123.379 | 1.0099 | 1.0632 |
| 9 | 122.657 | 118.728 | 116.779 | 117.129 | 1.0167 | 1.0030 |

### CPU and reference counts

Five alternating CPU runs per Pion build used `quic-dgram x25519 10000 5000 0` (dg),
`quic-hs x25519mlkem768 200` (pq) and `quic-stream x25519 16777216` (stream).
A separate RC run covered each scenario and build. All 54 outputs matched by scenario.
Use `env -u PION_RT_LIB pionc build --release --profile=cpu` or `--profile=rc`,
then set `PION_PROF_MODES` to 1 or 4 respectively and `PION_PROF_OUT` to the report path.
Shares use pooled self samples excluding profiler frames and including unresolved
external frames. Slab slow counts self samples in `pion_slab_raw_alloc_slow`.
Zero samples cannot establish zero calls. RC includes atomic increments and decrements.

| Scenario | Build | CPU samples | Profiler | External | Slab slow | RC operations | Top five named CPU functions |
| --- | --- | --- | --- | --- | --- | --- | --- |
| dg | A | 848 | 3 | 296 | 0 | 2311515 | `sha256_avx2` 153 (18.11%), `pattern` 92 (10.89%), `pion_crypto_accel_seal_fused` 36 (4.26%), `pion_crypto_accel_open_fused` 27 (3.20%), `ClientSide::on_datagram` 26 (3.08%) |
| dg | B0 | 827 | 0 | 275 | 0 | 2112871 | `sha256_avx2` 164 (19.83%), `pattern` 83 (10.04%), `pion_crypto_accel_open_fused` 32 (3.87%), `pion_crypto_accel_seal_fused` 29 (3.51%), `ClientSide::on_datagram` 28 (3.39%) |
| dg | B1 | 811 | 0 | 335 | 0 | 2044747 | `sha256_avx2` 156 (19.24%), `pattern` 79 (9.74%), `ClientSide::on_datagram` 31 (3.82%), `pion_crypto_accel_seal_fused` 28 (3.45%), `pion_crypto_accel_open_fused` 27 (3.33%) |
| pq | A | 878 | 0 | 102 | 0 | 1246547 | `sha256_avx2` 94 (10.71%), `ed64_verify_core` 85 (9.68%), `x25519_fe64` 71 (8.09%), `ge64_scalarmult_base` 57 (6.49%), `pion_destroy` 31 (3.53%) |
| pq | B0 | 888 | 0 | 105 | 1 | 1235747 | `sha256_avx2` 102 (11.49%), `x25519_fe64` 94 (10.59%), `ed64_verify_core` 82 (9.23%), `ge64_scalarmult_base` 37 (4.17%), `pion_rc_dec` 36 (4.05%) |
| pq | B1 | 890 | 0 | 96 | 0 | 1239147 | `ed64_verify_core` 90 (10.11%), `sha256_avx2` 85 (9.55%), `x25519_fe64` 84 (9.44%), `ge64_scalarmult_base` 56 (6.29%), `keccak_f1600` 31 (3.48%) |
| stream | A | 516 | 0 | 240 | 0 | 210692 | `sha256_avx2` 247 (47.87%), `put_dec` 5 (0.97%), `pion_crypto_accel_open_fused` 5 (0.97%), `pion_destroy` 3 (0.58%), `log_corpus` 2 (0.39%) |
| stream | B0 | 521 | 0 | 237 | 0 | 202579 | `sha256_avx2` 248 (47.60%), `put_dec` 6 (1.15%), `log_corpus` 4 (0.77%), `QuicEndpoint::receive_datagram` 3 (0.58%), `pion_bytes_blit` 3 (0.58%) |
| stream | B1 | 520 | 0 | 221 | 0 | 199283 | `sha256_avx2` 266 (51.15%), `put_dec` 4 (0.77%), `pion_bytes_alloc_uninit` 3 (0.58%), `pion_rc_dec` 3 (0.58%), `pion_destroy` 3 (0.58%) |

Batch reuse reduced DATAGRAM RC operations by 68,124 (3.22%) from B0
and 266,768 (11.54%) from A. Relative to B0, stream RC fell by 3,296
(1.63%) and PQ RC rose by 3,400 (0.28%). Only B0 had a slab slow-path
self sample, in PQ. The DATAGRAM profiles give no evidence of a change
in slow-path sample counts.

### DATAGRAM byte comparison

GNU objdump shows the 30-byte fast loop in `ClientSide::on_datagram` at
`0x163240–0x16325d` (A), `0x1636a0–0x1636bd` (B0) and `0x163a40–0x163a5d` (B1).
Two length comparisons against 999 precede each loop. Each loop has zero `jae`
instructions. Both conditional branches fit in the same 32-byte block.
The fallback retains both bounds checks.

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
