# pion_release

Publish Ed25519-signed desktop update feeds from a build job. The publisher uses
the updater's canonical signer and desktop manifest verifier and the S3 library's
SigV4 signer. Build the executable with the following command.

```sh
pionc build -o pion-release packages/pion_release
```

Use one feed directory per product and channel. Its platform entry points are
`latest-<os>-<arch>.json`. The installer is named `<os>-<arch>-<build>-<file>`
within the same directory. Existing `latest.json` clients can keep their old URL
during migration. Use a distinct `kind` per platform, such as
`app-macos-arm64`, to prevent clients from accepting another platform's manifest.

## S3 and R2

Create `release.json` with the write endpoint and the public directory that
serves the same objects. For R2 use region `auto`; for AWS S3 use the bucket's
region and regional endpoint.

```json
{
  "backend": "s3",
  "endpoint": "https://s3.example.com",
  "region": "us-east-1",
  "bucket": "updates",
  "prefix": "desktop/stable",
  "public_base": "https://updates.example.com/desktop/stable",
  "kind": "example-desktop",
  "channel": "stable"
}
```

Have the build job emit `build.json` alongside the final archive. The publisher
takes the version and integer build from that metadata, computes size and SHA-256
from the bytes it will send, and uses `file` as the basename suffix.

```json
{
  "version": "1.2.3",
  "build": 104,
  "file": "desktop.zip",
  "min_os": "10.15",
  "notes_url": "https://example.com/releases/1.2.3",
  "expires": 1893456000
}
```

Empty or omitted `min_os` and `notes_url` fields are omitted from the signed
canonical payload; legacy manifests that still contain `"min_os": ""` or
`"notes_url": ""` remain accepted when verifying live feeds.

To sign an expiry timestamp (Unix epoch seconds in `1..=9007199254740991`), either
set `"expires"` in `build.json` or pass `--expires-sec <N>` (TTL added to the
current UTC Unix timestamp). Providing both is rejected. When set, `"expires"` is
included in both the signed canonical payload and the top-level manifest JSON.

Inject `PION_RELEASE_ED25519_SEED` as a base64-encoded 32-byte Ed25519 seed.
Pass the base64-encoded 32-byte public key embedded in the client as
`--expected-pubkey`. Use `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`, and
`AWS_SESSION_TOKEN` when the credentials are temporary.

```sh
./pion-release publish release.json macos arm64 build.json \
  --archive desktop.zip --expected-pubkey "$UPDATE_PUBKEY"
```

Add `--initial` only to create an absent manifest. For a later publish the
candidate build must exceed the authenticated live build. The archive is put
with `If-None-Match: *`; a collision is reusable only when the stored bytes
match. The manifest is the last required write and carries the original live ETag in
`If-Match`, or `If-None-Match: *` for initialization (S3/R2 multi-base delta
publishes follow public verification with a best-effort conditional update of
`history-<os>-<arch>.json`). A conflicting writer
causes the command to fail. An uploaded archive can be reused on retry. The
public manifest must read back byte-for-byte and pass the client verifier.
Final readback checks the same URL as clients and allows up to 95.5 seconds
of backoff for stale responses and transient errors.

If public readback verification fails after the manifest write, the manifest may
already be live and the publisher exits 1. Check the public feed before retrying.
To roll back, rebuild from the earlier source with a higher version and build in
the archive's own metadata and run the regular `publish` command.

## GitHub Releases

Use `"backend": "github"` and set `owner`, `repo`, `kind` and `channel` in
`release.json`. Set `GH_TOKEN` with contents write access. Create a public,
mutable GitHub release for each channel in the same repository. The default
release tag is `latest-<channel>`, and `release_tag` overrides it. A channel
release holds every platform archive and `latest-<os>-<arch>.json` asset. The
first publish of each platform uses `--initial`. Clients read their manifest
from `/releases/download/<tag>/latest-<os>-<arch>.json`.

Serialize publishes in CI for each release tag. For an update, the publisher
uploads the archive and stages the new manifest before renaming the assets. It
keeps the previous manifest under a build-specific name and attempts to restore
it if the second rename fails. GitHub has no atomic asset swap, so the stable
manifest URL can briefly return 404 between the renames. Fetch it again if that
happens.

For loopback tests, set `allow_http` to true and override `api_base`,
`upload_base` and `download_base` with local `http://127.0.0.1:<port>` URLs.

## Optional differential updates

Add `--delta-mode binary` for a single binary, `--delta-mode mac-zip` for a ZIP
containing a top-level macOS app bundle, `--delta-mode linux-tar-gz` for Linux,
or `--delta-mode android-apk` for Android APKs.
In Linux mode, repeat `--delta-installed-file <rel-path>` for each ordinary
file the updater can read relative to its installed executable directory.
Give the tarball one top-level directory containing the application and its
installer. The installed paths are relative to the contents of that directory.
Use a Linux archive basename ending in `-<arch>-linux.tar.gz`, for example
`example-x64-linux.tar.gz`.
In Android APK mode, every deflated APK entry must be repacked with
`dev.invar.Delta repack` (JZlib level 6) before zipalign and signing, and the
client applier command must be passed via repeatable `--delta-apk-verify-arg <arg>`
flags (for example `--delta-apk-verify-arg java --delta-apk-verify-arg -Xmx256m
--delta-apk-verify-arg -cp --delta-apk-verify-arg <classes>
--delta-apk-verify-arg dev.invar.Delta --delta-apk-verify-arg apply`). Before
uploading a delta, `pion-release` invokes `<args...> <old.apk> <patch.delta> <out.apk>`
without a shell and requires `<out.apk>` to match the signed APK byte-for-byte;
if verification fails, that baseline's delta is discarded (and only the full APK
is published if no baseline succeeds).
Windows portable ZIP archives are unsupported. Use binary mode only with a
client that consumes SFDELTA1 single-binary patches.

```sh
./pion-release publish release.json linux x64 build.json \
  --archive example-x64-linux.tar.gz --expected-pubkey "$UPDATE_PUBKEY" \
  --delta-mode linux-tar-gz --delta-installed-file desktop
```

The publisher uses the current signed live release as its first baseline and
(after 0.2.3) up to `--delta-window <1..=16>` (default `8`) total baselines.
After generating the live (`N-1`) delta, when `--delta-window` is greater than
`1` and delta budget remains, both S3/R2 and GitHub Releases try reading an
Ed25519-signed `history-<os>-<arch>.json` sidecar in the same directory within
the remaining `--delta-deadline-sec` budget (degrading gracefully to the live
baseline alone on 404, timeout, or invalid signatures). Pass `--delta-window 1`
to restrict generation to the live baseline only without reading or writing
`history-<os>-<arch>.json`.
It verifies each baseline archive against its signed size and SHA-256 before
reading it, prepares the new target archive once per publish (caching inflated
new APK entries up to 256 MiB across baselines in `android-apk` mode), skips
failed or missing baselines fail-open, and stops older baselines while keeping
already verified deltas if `--delta-deadline-sec` expires. The old download is
capped at 128 MiB, and the old installed bytes and reconstructed output are each
capped at 256 MiB. The reconstructed output is a STORE ZIP for macOS, the
original uncompressed tar for Linux, the signed APK for Android, and the new
executable bytes for binary mode. After public verification of
`latest-<os>-<arch>.json`, S3/R2 publishes with `--delta-window > 1` update
`history-<os>-<arch>.json` (`Cache-Control: no-cache, max-age=0`, retaining up
to 16 recent builds) using conditional writes only (`If-None-Match: *` when
absent or `If-Match` with a strong loaded ETag, 10 s timeout), skipping the
update if the earlier history read failed or returned a missing/weak ETag so a
transient error never overwrites an existing index, and logging a warning
fail-open if the upload fails.

The publisher uploads the full archive first and verifies each delta at its
public URL before signing and mirroring its `raw` and `deltas` metadata.
If a baseline's delta step fails, the publisher logs a warning to stderr and
skips that baseline while keeping other verified deltas; if no baseline
succeeds, it publishes the full archive alone. `--delta-deadline-sec` sets the soft phase budget
(default 30 seconds), covering both delta generation and APK applier replay
verification (increase it for large APKs verified under a JVM); applier
stdout/stderr capture is capped at 1 MiB. Network operations use the remaining budget. Encoding
runs in the publisher process and checks the deadline between stages.
`--delta-max-ratio` sets the exclusive size cutoff as
a percentage of the full archive (default 80). Same-build reruns reuse the
already signed delta selection and verify the live manifest.

## Signing key rotation

For the first publish with a new signing key on either backend, set
`PION_RELEASE_ED25519_SEED` and `--expected-pubkey` to the new key pair.
Pass the old base64-encoded public key as `--prev-pubkey` to authenticate the
current manifest (and any signed `history-<os>-<arch>.json` sidecar) and
preserve the build watermark. The newly signed manifest and its public readback
are verified with the new key alone. Keep `--prev-pubkey` until both
`latest-<os>-<arch>.json` and `history-<os>-<arch>.json` have been re-signed by
the new key (for example, if a publish skipped or failed updating the history
sidecar due to a 412/500/timeout, missing/weak ETag, or `--delta-window 1`, do
not remove `--prev-pubkey` until a subsequent publish re-signs the sidecar, or
delete the stale sidecar if retiring the old key).

## Verification

```sh
pionc test --locked packages/pion_release
pionc build -o /path/to/pion-release packages/pion_release
python3 -B packages/pion_release/e2e/publish.py /path/to/pion-release
```

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.2.3 | Empty `min_os` and `notes_url` were always written to signed payloads as `""`, and signed `expires` was unsupported. | Empty `min_os` and `notes_url` are omitted from signed payloads (while legacy feeds containing `""` remain accepted), and optional `expires` (Unix epoch seconds in `1..=9007199254740991`) is supported via `build.json` `"expires"` or `--expires-sec <N>` (mutually exclusive) and written to both the signed payload and top-level manifest JSON. | Omit `min_os`/`notes_url` or leave them empty as desired; pass `build.json` `"expires"` or `--expires-sec <N>` to opt into signed expiry. |
| 0.2.2 | `check_delta_baseline` and `verify_manifest` capped `delta.from_build` at `2147483647L` (32-bit signed max), forcing feeds with larger JSON-safe build numbers to skip deltas. | `delta.from_build` uses `MAX_BUILD` (`9007199254740991L`), matching `release.build` and `updater`. | No action needed. |
| 0.2.1 | `--delta-mode` supported only `binary`, `mac-zip`, and `linux-tar-gz`. | `--delta-mode android-apk` emits `SFDELTA1` patches with transparent `inflate`/`deflate` ranges for changed deflated APK entries, verifies byte-exact reproduction of the signed APK via repeatable `--delta-apk-verify-arg` before upload (falling back to full-APK publish on mismatch), and records the signed APK hash and size in `raw`. | Repack Android APKs with `dev.invar.Delta repack` before zipalign/signing and pass `--delta-mode android-apk` with `--delta-apk-verify-arg <arg>...`. |
| 0.2.0 | Feeds published only a full archive. | Optional SFDELTA1 patches use the authenticated live baseline and appear in the signed feed after public verification. | Pass `--delta-mode` to opt in. |
| 0.1.4 | `verify_public` retried any valid signed manifest that differed byte-for-byte from the candidate, including a higher build from a concurrent publisher or a conflicting manifest with the same build. | `verify_public` only retries a differing valid signed manifest when its build is lower than the candidate build or it matches the exact authenticated pre-publish manifest; higher-build or same-build differing signed manifests fail immediately with no sleep. | No action needed. |
| 0.1.3 | Public readback failed on a single transient 404, 5xx, transport error or stale CDN response, and rerunning the same build after upload failed. | Public GETs retry transient 404 (except `--initial` live lookup), 408, 429, 5xx and transport errors with bounded exponential backoff and send `User-Agent: pion-release/0.1`; `verify_public` also retries stale valid manifests while failing immediately on permanent 4xx or invalid signatures; rerunning a build whose live manifest is byte-for-byte identical (including `--initial`) skips uploads and re-verifies publicly. | No action needed; keep `--initial` for first publishes and serialize publishes per release tag. |
| 0.1.2 | It did not compile with Pion 0.3.0: what it takes from `pion-packages` still said `#verify`. | It takes a commit of `pion-packages` that does not. | No action needed. |
| 0.1.1 | A signing-key change blocked publishing over an existing feed. | S3, R2 and GitHub Releases can publish with a new signing key over an authenticated previous manifest. | Pass the old public key as `--prev-pubkey` on the first publish with the new key. |
| 0.1.0 | Integrators maintained their own static release scripts. | `pion_release` publishes signed desktop feeds and versioned archives. | Build the CLI and configure a storage backend, platform and signing key. |
