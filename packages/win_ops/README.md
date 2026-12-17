# `win_ops` — generic Windows OS primitives for Pion

Two Windows operations that have no portable equivalent, behind a stateless C11 bridge
(`native/pion_win_ops.{h,c}`), plus the quoting helper they rest on:

| Function | Windows | Elsewhere |
| --- | --- | --- |
| `verify_authenticode(path)` / `verify_authenticode_with_options(path, opts)` | `WinVerifyTrust(WINTRUST_ACTION_GENERIC_VERIFY_V2)`, no UI; the signer read from the verified state | `Err(Unsupported)` once `path` is valid |
| `run_elevated(exe, args)` / `run_elevated_with_options(exe, args, opts)` | `ShellExecuteExW` `runas` (UAC), `WaitForSingleObject`, `GetExitCodeProcess` | `Err(Unsupported)` once every argument is valid |
| `quote_windows_args(args)` | pure | pure (same result) |

`[link.windows]` links `wintrust`, `crypt32` and `shell32`; every other target compiles the same
C source with no system library.

## API

```pion
import "win_ops"

fn check_installer(path : String, publisher_sha256 : String) -> Result[Unit, win_ops::WinOpsError] {
  let signer = win_ops::verify_authenticode(path)?
  if signer.sha256_hex != publisher_sha256 {
    return Err(win_ops::WinOpsError::Untrusted(0L, "unexpected signer " + signer.common_name))
  }
  Ok(())
}

fn install(path : String) -> Result[Int, win_ops::WinOpsError] {
  let opts = win_ops::ElevateOptions::{ working_dir: "", timeout_ms: 600000L, show_window: false }
  win_ops::run_elevated_with_options(path, ["/quiet", "/log", "C:\\Temp\\install log.txt"], opts)
}
```

- **`AuthenticodeOptions { check_revocation, allow_network }`**: `default()` checks revocation of
  the whole chain with network access (`WTD_REVOKE_WHOLECHAIN` + `WTD_REVOCATION_CHECK_CHAIN`);
  `offline()` uses cached revocation data only (`WTD_CACHE_ONLY_URL_RETRIEVAL`), so an uncached
  status is an `Untrusted` error rather than a network fetch. `check_revocation: false` sets
  `WTD_REVOKE_NONE` / `WTD_REVOCATION_CHECK_NONE`.
- **`AuthenticodeSigner`** (all fields public, immutable): `sha1_hex` / `sha256_hex` (lowercase hex
  digests of the leaf certificate's DER encoding; `sha1_hex` is the Windows thumbprint),
  `common_name`, `organization`, `locality`, `country` (subject CN / O / L / C, `""` when absent),
  `subject` (the full DN, `CERT_X500_NAME_STR`), `timestamped` (a verified Authenticode or
  RFC 3161 countersignature exists) and `trust_status` (the `WinVerifyTrust` status, `0`).
- **`ElevateOptions { working_dir, timeout_ms, show_window }`**: `default()` is the shell's
  default directory, no timeout (`-1`) and `SW_HIDE`. `timeout_ms = 0` only checks whether the
  program already exited; waits past `0xFFFFFFFE` ms are taken in slices, never turned into
  `INFINITE`. A timed-out program keeps running (its handle is closed). The exit code is the
  `DWORD` as a 32-bit `Int` (NTSTATUS-style codes are negative).
- **`quote_windows_args(args)`**: the inverse of `CommandLineToArgvW` / the Microsoft C runtime
  for every argument after the program name: arguments without space, tab, newline, vertical
  tab or quote are copied verbatim; others are quoted, `n` backslashes before a quote become
  `2n + 1`, backslashes before the closing quote are doubled; empty arguments become `""`.
  `run_elevated` quotes its arguments the same way.
- **`WinOpsError`**: `Unsupported`, `InvalidInput(why)` (empty path / program, NUL byte, invalid
  UTF-8, over 32767 UTF-16 code units), `NotFound(path)`, `Cancelled` (UAC declined,
  `ERROR_CANCELLED`), `Timeout`, `NotSigned` (`TRUST_E_NOSIGNATURE`), `Untrusted(status, why)`
  (the exact sign-extended `WinVerifyTrust` `LONG`: bad digest, untrusted root, expired, revoked,
  revocation unavailable, explicit distrust, …) and `OsError(code, why)` (`GetLastError()` /
  `HRESULT` and the failing call). `message()`, and `#into to_string` so `?` reaches `String`
  errors. `trust_status_text(status)` names a `WinVerifyTrust` status.

## Safety model

- **Verified identity, no TOCTOU**: the signer certificate is taken from the `WinVerifyTrust`
  state data of the verification itself (`WTHelperProvDataFromStateData` →
  `WTHelperGetProvSignerFromChain` → `WTHelperGetProvCertFromChain`) before
  `WTD_STATEACTION_CLOSE`, which runs on every exit; the path is never reopened.
- **One validator**: every text argument goes through `pion_win_ops_check_text` (strict UTF-8:
  no overlong forms, surrogates or values above U+10FFFF; no NUL; length in UTF-16 code units) on
  every platform before anything else, so non-Windows targets refuse exactly what Windows would
  and then return `Unsupported` with no side effect.
- **Output text**: certificate names are read with two-call `CertGetNameStringW` /
  `CertNameToStrW` (never truncated) and converted strictly to UTF-8 (lone surrogates and NUL
  refused, 64 KiB per field); the record crosses the FFI as `tag:u8 len:u32le value` entries,
  decoded strictly on the Pion side and freed with `pion_win_ops_free` right after the copy.
- **Stateless**: no handle table and no global mutable state; every function is thread-safe and
  every Pion value here is an immutable `Send` value.

## Testing

`native/pion_win_ops_test.c` (`sh scripts/c-suite.sh win_ops`: `-O2 -Werror`, ASan + UBSan, TSan)
checks the SHA-1 / SHA-256 vectors (FIPS 180-4 / RFC 3174 and every padding boundary), every
Unicode scalar value through both converters plus overlong / surrogate / truncated / NUL input,
quoting against a reference C runtime splitter on 20,000 random argument lists, the signer
record encoder and TLV walker, validation of both OS entry points, and 8 threads running all of
it at once. `win_ops_test.pion` covers the Pion API, and `e2e/threads` races 8 threads of quoting
round trips and validation. None of them verifies a real file or elevates anything; the Windows
branch is compiled and linked with
`x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror ... -lwintrust -lcrypt32 -lshell32`.
