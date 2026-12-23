# `keyring` — OS secret storage for Pion

Store small secrets (tokens, passwords, keys) in the operating system's secret store, with no
UI dependency. The native layer (`native/pion_keyring.{h,c}`, C11) talks to each platform
directly:

| Platform | `Keyring::system()` | `Keyring::file(root)` | Biometric policies |
| --- | --- | --- | --- |
| macOS | Keychain (`SecItem*`): the data-protection keychain when the process is entitled, else the login keychain for `Default` | `0600` atomic files | `SecAccessControlCreateWithFlags` (entitled processes) |
| iOS | Keychain (data protection) | `0600` atomic files | `SecAccessControlCreateWithFlags` |
| Windows | Credential Manager (`CredWriteW` / `CredReadW` / `CredDeleteW`, per-user, DPAPI-protected; secrets up to 2,560 bytes) | DPAPI-sealed files (`CryptProtectData`, entropy = entry name) | `UnsupportedPolicy` (Windows Hello needs `UserConsentVerifier` and a host window) |
| Android | Android Keystore AES-256-GCM key per entry (JNI), ciphertext in the file backend under a host-registered directory | `0600` atomic files | `UnsupportedPolicy` (`BiometricPrompt` needs a host activity); `WhenUnlockedThisDeviceOnly` on API 28+ |
| Linux, other POSIX | the file backend under `$XDG_DATA_HOME/pion-keyring` (else `~/.local/share/pion-keyring`) — no D-Bus / Secret Service daemon | `0600` atomic files | `UnsupportedPolicy` |

`[link.macos]` / `[link.ios]` link `Security` and `CoreFoundation`, `[link.windows]` links
`advapi32` and `crypt32`, `[link.linux]` links `pthread`; nothing else is needed.

## API

```pion
import "keyring"

fn remember(token : String) -> Result[Unit, keyring::KeyringError] {
  keyring::set_string("com.example.sync", "default", token)
}

fn recall() -> Result[Option[String], keyring::KeyringError] {
  keyring::get_string("com.example.sync", "default", prompt="Unlock your sync token")
}

fn headless_store(dir : String, key : Bytes) -> Result[Unit, keyring::KeyringError] {
  // Deterministic, never touches the host keychain: tests, CI, servers.
  keyring::Keyring::file(dir).set("signing", "v1", key)
}
```

- **`Keyring`**: `system()`, `file(root)`, `is_file`, `root_dir`, `capabilities() ->
  Capabilities { backend, available, biometry, hardware_isolation, persistent }`,
  `supports(policy)`, `set(service, account, secret, policy?, prompt?)`, `set_string`,
  `get(service, account, prompt?) -> Option[Bytes]`, `get_string`, `delete -> Bool` (`true` when
  something was removed), `exists -> Bool` (never reads the secret or prompts, except Windows,
  which reads the credential without UI). The free functions `set` / `get` / `delete` / `exists`
  / `set_string` / `get_string` / `capabilities` use the system store. A `Keyring` holds no
  native handle: it is an immutable `Send` value, and every method is thread-safe.
- **`AccessPolicy`**: `Default` (after first unlock, this device only), `WhenUnlockedThisDeviceOnly`,
  `BiometryAny`, `BiometryCurrentSet` (re-enrolling invalidates the entry), `UserPresence`
  (biometry or passcode). A backend that cannot enforce a policy returns `UnsupportedPolicy` —
  or `BackendUnavailable` when it could but not in this process (an unentitled macOS binary) —
  and stores nothing: a policy is never silently downgraded.
- **`KeyringError`**: `NotFound`, `InvalidArg`, `AccessDenied`, `AuthCanceled`, `AuthFailed`,
  `UnsupportedPolicy`, `BackendUnavailable`, `QuotaExceeded`, `NoMemory`, `IoError(os_code)`,
  `Internal`; `status`, `os_code`, `message`. No error ever carries a name or secret.
- **Limits**: `service` and `account` are 1..=255 bytes of UTF-8 without NUL, `prompt` at most
  1,024 bytes, a secret 0..=65,536 arbitrary bytes (`QuotaExceeded` beyond, or beyond 2,560 on
  the Windows Credential Manager).
- **Hygiene**: every native copy of a secret is zeroed (`memset_s` / `explicit_bzero` /
  `SecureZeroMemory`) before it is freed, including the `CFData` the Keychain returns and the Java
  arrays on Android; `zeroize(bytes)` wipes a caller's own buffer, and `set_string` /
  `get_string` wipe their intermediate bytes (a Pion `String` itself cannot be wiped).
- **Android**: the host registers its `JavaVM` from C with
  `pion_keyring_android_register_vm(jvm)` and an app-private directory with
  `pion_keyring_android_set_data_dir` (or `keyring::android_set_data_dir`); until both happened
  the system store is `BackendUnavailable`. No package name or alias prefix is hard-coded.

## Apple data-protection keychain

`Keyring::apple_data_protection()` selects only the data-protection keychain on macOS and iOS.
Reads support an authentication prompt, and existence checks suppress authentication UI.
Writes update existing items in place and return any update error without deleting the old item.
`Cleanup` and `Keep` both write only to this keychain. `Mirror` returns `BackendUnavailable`.
A missing entitlement returns `BackendUnavailable` for reads, writes, deletes and existence checks.
On other platforms, capabilities report `available: false` and operations return `BackendUnavailable`.

## Keeping legacy credentials during a rollout

On macOS, `Keyring::system().set` and `set_string` take an optional
`legacy=LegacyWriteMode::…` argument. The top-level functions take the same argument.
C callers use `pion_keyring_set_with_flags` with one of these values.

| Mode | C flags | Behavior |
| --- | --- | --- |
| `Cleanup` | `0` | Default. A successful data-protection write attempts to remove the login-keychain copy. |
| `Keep` | `PION_KEYRING_SET_KEEP_LEGACY` (1) | A successful data-protection write leaves the login copy as it was. After rotating a token, the login copy still holds the old token. |
| `Mirror` | `PION_KEYRING_SET_MIRROR_LEGACY` (2) | Writes the data-protection entry first, then writes the same bytes to the login keychain. Requires `AccessPolicy::Default`. |

`Keep` uses the ordinary single-store write on other platforms, with `Keyring::file`,
and when macOS only has the login keychain. `Mirror` returns `BackendUnavailable`
when either store is unavailable. A stronger policy returns `UnsupportedPolicy` before either write,
and combining flags returns `InvalidArg`. If the login write fails after DP succeeds, the call
returns that error and the DP store keeps the new value. The caller can retry with the same bytes
after resolving the error. Serialize writes and deletes for a credential across processes while
mirroring, since the two keychains have separate transactions. A system delete on macOS still
attempts both stores.

On Windows, `LegacySource::WindowsCredential(target)` uses the original generic
Credential Manager `TargetName`, including any separators the caller used. Supply 1–1024 UTF-8
bytes with no NUL. The C locator contains the single key `target` and has source kind
`PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL`. Read, delete and migrate reject an invalid locator
with `InvalidArg` on every platform. A valid locator outside Windows returns `BackendUnavailable`.
`available()` reports platform support for the source kind. A zero-byte credential reads as
`Some` empty bytes. Migration keeps the original by default and rejects a source whose target
matches the canonical Windows system destination case-insensitively. Standard system reads and
writes continue to address `<len>:<service>:<account>`.


## File backend

`root` is created `0700` when missing (its parent must exist) and must be a directory owned by
the effective user with no group / other permission bits, opened `O_DIRECTORY | O_NOFOLLOW`
(trailing separators are dropped first, since `open("link/", O_NOFOLLOW)` would follow the link).
Anything else is `AccessDenied`.

- An entry is one file named by the lowercase hex SHA-256 of the length-prefixed
  `(service, account)` pair, so `..`, `/`, `\` or any other name can never leave `root`. The record
  (`PKR1`, the two names, the payload) repeats both names and is checked on every read.
- Writers hold an exclusive `flock` on `root` and publish through a random
  `O_CREAT | O_EXCL | O_NOFOLLOW` `0600` temporary: write, `fsync`, `renameat`, `fsync(root)`. The
  replaced record is overwritten with zeros after the rename; `delete` unlinks the entry and then
  zeroes it through the descriptor it validated. Only a file no name points at any more is zeroed.
- Readers take no lock. The entry is opened `O_NOFOLLOW | O_NONBLOCK`, `fstat`-checked (regular,
  owned, at most `0600`, exactly one link) and re-checked after the read: if a writer unlinked it meanwhile
  (`st_nlink == 0`) the reader takes a shared `flock` (granted once that writer is done) and reads
  again, so a reader never returns a torn or zeroed secret.
- A symbolic link, hard link, FIFO, directory or group/other-accessible file in place of an entry
  is `AccessDenied` (`set` replaces a planted link itself and never writes through or zeroes it).
- Windows: the same layout under a directory that is not a reparse point, the payload sealed
  with DPAPI, `LockFileEx` on `root\.lock` for writers, replacement by one atomic
  `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` (the sealed old record is not
  rewritten first, so a crash leaves the old or the new record), `delete` marking the entry
  delete-on-close before zeroing it, readers retrying records they cannot unseal.
- Android: the entry name is AES-GCM additional authenticated data, so a ciphertext copied
  under another entry fails to decrypt.

## Tests and benchmark

```sh
pionc test packages/keyring                      # file backend, validation, attacks, policies
sh scripts/c-suite.sh keyring                    # C11: -O2, ASan+UBSan, TSan (8-thread race)
pionc run packages/keyring/e2e/threads           # 8 Pion threads racing set/get/exists/delete
PION_KEYRING_SYSTEM_PROBE=1 pionc run packages/keyring/e2e/threads   # also the platform store
PIONC=/path/to/pionc sh packages/keyring/bench/run_bench.sh          # vs a Rust --release twin
```

Results (11 alternating rounds, fat-LTO Rust twin issuing the same system calls, byte-identical
stdout SHA-256 on both hosts; above 1.00x means Pion is faster):

| Workload | Linux x86_64 (ext4/overlay) Pion / Rust | macOS ARM64 (APFS, shared host) Pion / Rust |
| --- | --- | --- |
| file `set` overwrite 64 B (2 fsyncs + zeroing) | 7.09 ms / 7.14 ms — 1.006x | 216 µs / 212 µs — 0.979x |
| file `get` 64 B | 9.59 µs / 11.25 µs — 1.173x | 22.6 µs / 23.7 µs — 1.048x |
| file `exists` (half misses) | 5.26 µs / 7.21 µs — 1.371x | 10.1 µs / 10.9 µs — 1.087x |
| file `set` + `get` + `delete` | 9.37 ms / 9.37 ms — 1.000x | 328 µs / 328 µs — 0.999x |
| login keychain `set` + `get` + `delete` (vs `security-framework` 3.7) | — | 7.98 ms / 7.81 ms — 0.980x |

Neither `pionc test` nor the default C suite writes to the platform store, so CI never touches a
host keychain. `PION_KEYRING_SYSTEM_PROBE=1` (C suite binary or `e2e/threads`) runs real round
trips under a random service name and deletes every entry afterwards; a store this process may
not use answers `AccessDenied` / `BackendUnavailable` (e.g. stronger policies in an unsigned macOS
binary, `errSecMissingEntitlement`).

v0.1.0 verifies Windows and Android by cross-compiling (`zig cc -target x86_64-windows-gnu`, NDK
`clang --target=aarch64-linux-android24`, `-Wall -Wextra -Werror`); running them in CI, Windows
Hello and Android `BiometricPrompt` policies are later milestones.
