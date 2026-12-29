# `win_ops` — generic Windows OS primitives for Pion

Windows operations that have no portable equivalent, behind a C11 bridge
(`native/pion_win_ops.{h,c}`), plus the quoting helper they rest on:

| Function | Windows | Elsewhere |
| --- | --- | --- |
| `verify_authenticode(path)` / `verify_authenticode_with_options(path, opts)` | `WinVerifyTrust(WINTRUST_ACTION_GENERIC_VERIFY_V2)`, no UI; the signer read from the verified state | `Err(Unsupported)` once `path` is valid |
| `run_elevated(exe, args)` / `run_elevated_with_options(exe, args, opts)` | `ShellExecuteExW` `runas` (UAC), `WaitForSingleObject`, `GetExitCodeProcess` | `Err(Unsupported)` once every argument is valid |
| `quote_windows_args(args)` | pure | pure (same result) |
| `is_admin()` (v0.2) | `IsUserAnAdmin()` | `Err(Unsupported)` |
| `known_folder(folder)` (v0.2) | `SHGetKnownFolderPath` (local GUID copies), `CoTaskMemFree` | `Err(Unsupported)` |
| `NamedMutex::try_acquire(name)` / `.release()` (v0.2) | `CreateMutexW` + `WaitForSingleObject(0)` / `ReleaseMutex` + `CloseHandle` | `Err(Unsupported)` once `name` is valid |
| `verify_path_security(path, require_dir, policy)`, `verify_dir_security`, `verify_admin_only_dir` (v0.2) | one `CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)` handle: attributes, final path, drive type, DOS device, owner + DACL | `Err(Unsupported)` once valid |
| `ensure_admin_only_dir(path)` (v0.2) | `CreateDirectoryW` with an admin-only SDDL, then the `AdminOnly` check | `Err(Unsupported)` once valid |
| `move_file_ex(src, dst, replace_existing, delay_until_reboot)` (v0.2) | `MoveFileExW` | `Err(Unsupported)` once valid |
| `reg_get_string` / `reg_set_string` / `reg_get_dword` / `reg_set_dword` / `reg_delete_value` / `reg_delete_tree` (v0.2) | `RegOpenKeyExW` / `RegCreateKeyExW` / `RegQueryValueExW` / `RegSetValueExW` / `RegDeleteValueW` / `RegDeleteTreeW` on `HKLM` / `HKCU` | `Err(Unsupported)` once valid |
| `shell_notify_assoc_changed()` (v0.2) | `SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL)` | `Err(Unsupported)` |
| `wait_pid_exit_code(pid, timeout_ms)` (v0.2) | `OpenProcess(SYNCHRONIZE \| PROCESS_QUERY_LIMITED_INFORMATION)`, sliced wait, `GetExitCodeProcess` | `Err(Unsupported)` once `pid > 0` |
| `raw_command_line()` (v0.3) | `GetCommandLineW()` | `Err(Unsupported)` |
| `spawn_raw_cmdline(exe, cmdline, wait_ms)` (v0.3) | `CreateProcessW` with a writable command-line copy, sliced wait, `GetExitCodeProcess` | `Err(Unsupported)` once valid |
| `create_shortcut(..)` / `read_shortcut(lnk_path)` (v0.3) | COM `IShellLinkW` + `IPersistFile` + `IPropertyStore` (`PKEY_AppUserModel_ID`), local GUID copies | `Err(Unsupported)` once valid |
| `shell_open(target)` (v0.3) | `ShellExecuteW(NULL, "open", ..)` in a balanced STA | `Err(Unsupported)` once valid |
| `message_box_error(title, body)` (v0.3) | `MessageBoxW(MB_OK \| MB_ICONERROR)` | `Err(Unsupported)` once valid |
| `set_default_dll_directories_system32()` (v0.3) | `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`, resolved at run time | `Err(Unsupported)` |
| `system_directory()` (v0.3) | `GetSystemDirectoryW`, grown until it fits | `Err(Unsupported)` |
| `run_elevated_raw_with_options(exe, parameters, opts)` (v0.3.1) | `ShellExecuteExW` `runas` with a raw `lpParameters`, as `run_elevated_with_options` | `Err(Unsupported)` once every argument is valid |

`[link.windows]` links `wintrust`, `crypt32`, `shell32`, `advapi32`, `ole32` and (v0.3, for
`MessageBoxW`) `user32` — never `uuid` or `propsys`: every CLSID, IID and `PROPERTYKEY` is a local
copy and `PropVariantClear` / `CoTaskMemAlloc` / `CoInitializeEx` come from `ole32`. Every other
target compiles the same C source with no system library (off Windows the
handle table is not even compiled outside the C test build).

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

// One instance at a time, a private admin-only state directory, a file association.
fn setup() -> Result[Unit, win_ops::WinOpsError] {
  let lock = match win_ops::NamedMutex::try_acquire("Global\\example-setup")? {
    Some(m) => m
    None => return Err(win_ops::WinOpsError::InvalidInput("another setup is running"))
  }
  // Keep the result: a `?` here would return early and skip the release.
  let result = setup_locked()
  let _ = lock.release() // always, on the thread that acquired it
  result
}

fn setup_locked() -> Result[Unit, win_ops::WinOpsError] {
  let data = win_ops::known_folder(win_ops::KnownFolder::ProgramData)?
  win_ops::verify_dir_security(data, win_ops::AdminAclPolicy::ManagedParent)?
  win_ops::ensure_admin_only_dir(data + "\\Example")?
  win_ops::reg_set_string(win_ops::RegHive::CurrentUser, "Software\\Classes\\.example", "", "Example.Doc")?
  win_ops::shell_notify_assoc_changed()
}
```

- **`AuthenticodeOptions { check_revocation, allow_network }`**: `default()` checks revocation of
  every certificate of the chain, root included, with network access (`WTD_REVOKE_WHOLECHAIN` +
  `WTD_REVOCATION_CHECK_CHAIN`); `offline()` uses cached CRL / OCSP data only
  (`WTD_CACHE_ONLY_URL_RETRIEVAL`), so a status missing from the cache is an `Untrusted` error
  (e.g. `CRYPT_E_REVOCATION_OFFLINE`) rather than a network fetch. Whatever CryptoAPI cannot
  determine is reported with its exact status, never treated as "not revoked".
  `check_revocation: false` sets `WTD_REVOKE_NONE` / `WTD_REVOCATION_CHECK_NONE`;
  `no_revocation()` (v0.2) is that with no network access
  (`WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL`).
- **`AuthenticodeSigner`** (all fields public, immutable) describes the **primary signer**:
  signer 0 of the verified state and its leaf certificate. Nested (dual) signatures of a PE file
  are not enumerated. Fields: `sha1_hex` / `sha256_hex` (lowercase hex digests of the leaf
  certificate's DER encoding; `sha1_hex` is the Windows thumbprint), `common_name`,
  `organization`, `locality`, `country` (subject CN / O / L / C, `""` when absent), `subject`
  (the full DN, `CERT_X500_NAME_STR`), `timestamped` (a countersigner of type
  `SGNR_TYPE_TIMESTAMP` — Authenticode or RFC 3161 — verified with `dwError == 0` and a non-empty
  chain; other countersigners do not count), `trust_status` (the `WinVerifyTrust` status, `0`)
  and, since v0.2, `issuer_sha256_hex` (SHA-256 of the DER encoding of chain element 1 of the
  same verified state, the certificate that issued the leaf; `""` only for a chain of one: a
  longer chain whose element 1 cannot be read is an `OsError`, never an empty digest).
- **`ElevateOptions { working_dir, timeout_ms, show_window }`**: `default()` is the shell's
  default directory, no timeout (`-1`) and `SW_HIDE`. `timeout_ms` bounds only the wait for the
  started program to exit, from the moment `ShellExecuteExW` returns: the time the user spends on
  the UAC prompt is not bounded. `timeout_ms = 0` only checks whether the program already exited;
  waits past `0xFFFFFFFE` ms are taken in slices, never turned into `INFINITE`. A timed-out program
  keeps running (its handle is closed). The exit code is the `DWORD` as a 32-bit `Int`
  (NTSTATUS-style codes are negative).
- **COM**: the bridge does not initialize COM. Elevating an executable works from any thread; when
  the target is not an executable (a document, a shortcut, a file association), `ShellExecuteExW`
  may load shell extensions, which Microsoft documents as needing COM initialized on the calling
  thread (`CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)`), so call it from
  such a thread in that case.
- **`quote_windows_args(args)`**: for the arguments **after the program name** (`argv[1..]`, what
  `lpParameters` holds), never the program name itself (`argv[0]` is parsed with other rules): the
  inverse of `CommandLineToArgvW` / the Microsoft C runtime. Arguments without space, tab,
  newline, vertical tab or quote are copied verbatim; others are quoted, `n` backslashes before a
  quote become `2n + 1`, backslashes before the closing quote are doubled; empty arguments become
  `""`. `run_elevated` quotes its arguments the same way. Lists that cannot fit (more than 16384
  arguments, or more than 3 × 32767 bytes of content) are refused before anything is allocated.
- **`WinOpsError`**: `Unsupported`, `InvalidInput(why)` (empty path / program, NUL byte, invalid
  UTF-8, over 32767 UTF-16 code units), `NotFound(path)` (`ERROR_FILE_NOT_FOUND` /
  `ERROR_PATH_NOT_FOUND`, raw or as an `HRESULT`), `Cancelled` (UAC declined, `ERROR_CANCELLED`),
  `Timeout`, `NotSigned` (`TRUST_E_NOSIGNATURE` with `TRUST_E_NOSIGNATURE`,
  `TRUST_E_SUBJECT_FORM_UNKNOWN` or `TRUST_E_PROVIDER_UNKNOWN` as the last error; any other last
  error, or none, is `OsError` with its code), `Untrusted(status, why)`
  (the exact sign-extended `WinVerifyTrust` `LONG`: bad digest, untrusted root, expired, revoked,
  revocation unavailable, explicit distrust, …) and `OsError(code, why)` (`GetLastError()` /
  `HRESULT` and the failing call). `message()`, and `#into to_string` so `?` reaches `String`
  errors. `trust_status_text(status)` names a `WinVerifyTrust` status. v0.2 adds
  `ReparsePoint(why)` (a symbolic link, junction or mount point, or a file where a directory was
  required), `UnsafeAcl(why)` (owner / DACL against the policy, or an unreadable security
  descriptor) and `NonLocalVolume(why)` (UNC / volume path, not `DRIVE_FIXED`, or a redirector).
  Adding variants is the 0.2 breaking change: exhaustive `match`es need the three new arms.

### v0.2.0

- **`is_admin()`**: `IsUserAnAdmin()`, true only with an elevated administrator token.
- **`known_folder(folder)`**: `KnownFolder::{ProgramFiles, ProgramFilesX64, ProgramData,
  LocalAppData, Profile, Desktop, Programs, CommonPrograms, PublicDesktop}` through
  `SHGetKnownFolderPath(id, 0)` (so the folder must exist; a missing one is `NotFound`), strict
  UTF-16 → UTF-8, `CoTaskMemFree` on every exit. `ProgramFilesX64` is unavailable to 32-bit
  processes.
- **`NamedMutex`**: `try_acquire(name)` → `Ok(Some(mutex))` (also when the previous owner died
  holding it: `WAIT_ABANDONED`), `Ok(None)` while someone else holds it (the OS handle is closed
  again at once). `name`: 1..=260 UTF-16 code units, no NUL, `Global\` / `Local\` prefix
  allowed. **Thread affinity**: a Win32 mutex is owned by the thread that acquired it, so only
  that thread can `release()` it; any other thread gets `OsError(288, "ReleaseMutex: mutex is
  owned by another thread")` and nothing changes (the owner can still release it). A second
  `release()` (or one on any copy after the first) is
  `InvalidInput("named mutex handle is invalid or already released")`. Win32 mutexes are
  recursive: the owning thread acquiring the same name again gets a second handle that must be
  released too. A mutex never released is released by Windows when its thread ends (the next
  owner sees it abandoned). Its table entry holds an `OpenThread(SYNCHRONIZE)` handle to the
  owning thread, signalled exactly when that thread has ended: `release` checks it first and
  compares thread ids only while the owner is still alive (a thread id is unique while its thread
  runs); such an entry is reclaimed — both handles closed, never
  `ReleaseMutex` — by the next `release()` of any copy (`InvalidInput(..)`, as for a released
  handle) or by `try_acquire` when the 1024-entry table is full, so threads that end without
  releasing never exhaust it. Release on every path: keep the protected work's `Result`, release,
  then return it (see the example above).
- **`verify_path_security(path, require_dir, policy)`** (and `verify_dir_security(path, policy)`
  = `require_dir: true`, `verify_admin_only_dir(path)` = `AdminOnly`): everything goes through one
  handle opened without following links, so nothing can be swapped between the checks:
  `ReparsePoint` for a reparse point (or a file when a directory is required), `NonLocalVolume`
  unless the final path (`GetFinalPathNameByHandleW(VOLUME_NAME_DOS)`, grown until it fits) is
  `\\?\X:\...` on a `DRIVE_FIXED` drive whose `QueryDosDeviceW` target is no network redirector
  (`\Device\Mup`, `\Device\LanmanRedirector`, `\Device\WebDavRedirector`, `\??\UNC\`) **and** the
  same handle's `VOLUME_NAME_GUID` path starts with an exact `\\?\Volume{GUID}\` root that
  `GetDriveTypeW` also reports `DRIVE_FIXED` (a drive letter can be remapped between calls; the
  volume GUID cannot), `UnsafeAcl` unless the owner is
  SYSTEM, Administrators or TrustedInstaller and every allow ACE for another SID stays within
  the `AdminAclPolicy`:

  | Policy | Non-administrator allow mask | Inherit-only ACEs | CREATOR OWNER |
  | --- | --- | --- | --- |
  | `AdminOnly` | `0` (none) | checked | like any SID |
  | `NonAdminReadExec` | `0xA01200A9` (read + execute) | checked | inherit-only only |
  | `ManagedParent` | `0xA01201BF` (what `ProgramData` grants users: read, execute, create files / folders, write data / EA / attributes; never `DELETE`, `FILE_DELETE_CHILD`, `WRITE_DAC`, `WRITE_OWNER`, `GENERIC_WRITE`, `GENERIC_ALL`) | ignored (children only) | like any SID |

  Deny ACEs are skipped; any ACE type other than access-allowed / access-denied (object,
  callback, unknown) is refused. Only `path` itself is checked, not its ancestors: check each
  level that matters (e.g. `ManagedParent` on `ProgramData`, then `AdminOnly` below it).
- **`ensure_admin_only_dir(path)`**: `CreateDirectoryW` with
  `O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)` (owner Administrators, protected DACL: SYSTEM and
  Administrators full control, inherited), then — created or already there — the same check as
  `verify_admin_only_dir`, so an existing directory is never trusted unchecked. The parent must
  exist; setting that owner needs an elevated administrator.
- **`move_file_ex(src, dst, replace_existing, delay_until_reboot)`**: `MOVEFILE_WRITE_THROUGH`
  for immediate moves, `MOVEFILE_DELAY_UNTIL_REBOOT` otherwise (administrator only), plus
  `MOVEFILE_REPLACE_EXISTING`; with `delay_until_reboot`, `dst == ""` deletes `src` at reboot and
  cannot be combined with `replace_existing`.
- **Registry** (`RegHive::{LocalMachine, CurrentUser}`; `subkey` required, `name == ""` is the
  default value; the process's default registry view is used — a 64-bit process the 64-bit view,
  a 32-bit WOW64 process the 32-bit view, no `KEY_WOW64_*` view selected explicitly):
  `reg_get_string` reads `REG_SZ` /
  `REG_EXPAND_SZ` (not expanded) up to 1 MiB (the read buffer never grows past it), never
  truncated, trailing NULs dropped, then at most 524287 UTF-16 code units (larger:
  `OsError(234)`, `ERROR_MORE_DATA`); an odd byte count, an inner NUL, an unpaired surrogate or
  any other type is `OsError(13)`; `reg_set_string` writes `REG_SZ` (key created when missing, value up to
  524287 UTF-16 code units); `reg_get_dword` / `reg_set_dword` take exactly 4-byte `REG_DWORD`
  values `0..=0xFFFFFFFF`; `reg_delete_value`; `reg_delete_tree` (`RegDeleteTreeW`) refuses an
  empty subkey or one made only of separators, so a hive root is never deleted. A missing key or
  value is `NotFound`.
- **`shell_notify_assoc_changed()`**: `SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL,
  NULL)` after association edits.
- **`wait_pid_exit_code(pid, timeout_ms)`**: `pid > 0` (else `InvalidInput("pid must be
  positive")`); `Ok(Some(code))` once it exited, `Ok(None)` while it runs past `timeout_ms`
  (`< 0` forever, waits past `0xFFFFFFFE` ms in slices as in `run_elevated`), `NotFound` when no
  such process can be opened. Pids are reused after a process ends and its last handle closes.

### v0.3.0

```pion
fn relaunch_and_pin() -> Result[Unit, win_ops::WinOpsError] {
  win_ops::set_default_dll_directories_system32()? // before any DLL is loaded by name
  let line = win_ops::raw_command_line()? // exactly as Windows holds it
  let sys = win_ops::system_directory()?
  let (pid, code) = win_ops::spawn_raw_cmdline(sys + "\\cmd.exe", "cmd.exe /c exit 3", 5000L)?
  let _ = (line, pid, code) // code == Some(3) once it exited within 5 s
  let programs = win_ops::known_folder(win_ops::KnownFolder::Programs)?
  win_ops::create_shortcut(
    programs + "\\Example.lnk", "C:\\Program Files\\Example\\example.exe", "", "--start", "", 0,
    "Example.App", "Example",
  )?
  let info = win_ops::read_shortcut(programs + "\\Example.lnk")?
  if info.app_user_model_id != "Example.App" {
    return win_ops::message_box_error("Example", "unexpected shortcut")
  }
  win_ops::shell_open("https://example.com/")
}
```

- **`raw_command_line()`**: `GetCommandLineW()` (a NULL answer reads as `""`), strict UTF-16 →
  UTF-8, never truncated — the line before any splitting, e.g. to re-launch with it verbatim.
- **`spawn_raw_cmdline(exe, cmdline, wait_ms)`**: `CreateProcessW(exe, cmdline, NULL, NULL,
  FALSE, 0, NULL, NULL, ..)`. `exe` is required (1..=32767 UTF-16 code units) and is not searched
  on `PATH`; a non-empty `cmdline` is converted to UTF-16 and passed verbatim without argv splitting
  or quoting as `lpCommandLine` in a writable heap copy
  (the API may modify it); an empty `cmdline` passes `NULL`, and Windows then uses `exe` as the
  command line. It holds at most `MAX_CMDLINE` = 32766 code units (32767 `wchar_t` with the
  terminator); by convention it starts with the program name — quote the rest with
  `quote_windows_args`. The thread handle is closed at once. `wait_ms <= 0` returns
  `Ok((pid, None))` at once; `wait_ms > 0` waits on the process handle (slices of at most
  `0xFFFFFFFE` ms, never `INFINITE`) and returns `Ok((pid, Some(exit code)))` once it exited or
  `Ok((pid, None))` while it still runs (it is never terminated). A missing program is
  `NotFound(exe)`; the process handle is closed on every exit.
- **Shortcuts**: `create_shortcut(lnk_path, target, work_dir, args, icon_path, icon_index,
  app_user_model_id, description)` — `lnk_path` and `target` required, the rest left unset when
  `""` — and `read_shortcut(lnk_path) -> ShortcutInfo { target, work_dir, args, icon_path,
  icon_index, app_user_model_id, description }` (`#derive(Eq)`, `""` for anything unset). Both go
  through `CoCreateInstance(CLSID_ShellLink)` → `IShellLinkW` / `IPersistFile` and make
  `lnk_path` absolute with `GetFullPathNameW` first (relative paths work). A non-empty
  `app_user_model_id` is written as `PKEY_AppUserModel_ID` through `IPropertyStore`: a
  `VT_LPWSTR` whose string comes from `CoTaskMemAlloc` (what `PropVariantClear` frees), then
  `Commit`. `IPersistFile::Save(path, TRUE)` counts only `S_OK` as success (`S_FALSE` means nothing
  was saved). Reading loads with `STGM_READ`, reads the target with `SLGP_RAWPATH` (environment
  references kept), every getter into its own 32768 UTF-16 code unit buffer (the bridge adds no `MAX_PATH` limit,
  but `IShellLinkW::GetPath` itself is still bounded by the Windows Shell's `MAX_PATH`), and the
  AppUserModelID only when it is a `VT_LPWSTR` (`VT_EMPTY` or another type reads as `""`;
  `PropVariantClear` always runs). Only `E_NOINTERFACE` from `QueryInterface(IPropertyStore)`
  means "no AppUserModelID"; any other failed `QueryInterface` or `GetValue` (e.g.
  `E_OUTOFMEMORY` → `OsError(.., "out of memory")`) is an error at the property-store stage, never a silent `""`
  (`pion_win_ops_classify_prop_store_hr`, pure and C-tested). The fields cross
  the FFI as a strict `tag:u8 len:u32le` record (`pion_win_ops_pack_shortcut`, tags 1..7, the
  icon index as 4 little-endian bytes) decoded strictly in Pion. A missing file or directory —
  `ERROR_FILE_NOT_FOUND` / `ERROR_PATH_NOT_FOUND` raw or as `HRESULT`, `STG_E_FILENOTFOUND`,
  `STG_E_PATHNOTFOUND` (`pion_win_ops_is_missing_hr`) — is `NotFound(lnk_path)`.
- **`shell_open(target)`**: `ShellExecuteW(NULL, "open", target, NULL, NULL, SW_SHOWNORMAL)`; the
  result goes through `pion_win_ops_classify_shell_execute`: `> 32` succeeds, `SE_ERR_FNF` /
  `SE_ERR_PNF` (2 / 3) are `NotFound(target)`, `SE_ERR_OOM` (8) is out of memory, any other value
  `<= 32` is `OsError(value, "ShellExecuteW failed ..")`.
- **`message_box_error(title, body)`**: `MessageBoxW(NULL, body, title, MB_OK | MB_ICONERROR)`,
  both texts may be empty; it returns once the user closed the box (`0` from the API is
  `OsError`).
- **`set_default_dll_directories_system32()`**: `SetDefaultDllDirectories(0x800)`
  (`LOAD_LIBRARY_SEARCH_SYSTEM32`), looked up in `kernel32` with `GetProcAddress` (converted with
  `memcpy`, no function-pointer cast); missing → `OsError(127)` (`ERROR_PROC_NOT_FOUND`).
- **`system_directory()`**: `GetSystemDirectoryW`, the buffer grown (from `MAX_PATH + 1`, four
  attempts) until the answer fits.
- **COM** (shortcuts, `shell_open`): `CoInitializeEx(NULL, COINIT_APARTMENTTHREADED |
  COINIT_DISABLE_OLE1DDE)` on the calling thread; `S_OK` / `S_FALSE` are balanced by
  `CoUninitialize` after every COM object was released, `RPC_E_CHANGED_MODE` (the thread is already
  in a multithreaded apartment) is used as it is and never uninitialized, any other failure is
  `OsError` at `CoInitializeEx`.

### v0.3.1

```pion
// NSIS-style installers read `/D=` themselves: it must come last and unquoted, even with spaces,
// which `CommandLineToArgvW` quoting cannot produce.
fn install_to(path : String) -> Result[Int, win_ops::WinOpsError] {
  let opts = win_ops::ElevateOptions::{ working_dir: "", timeout_ms: 600000L, show_window: false }
  win_ops::run_elevated_raw_with_options(path, "/S /D=C:\\Program Files\\Example", opts)
}
```

- **`run_elevated_raw_with_options(exe_path, parameters, opts)`**: `run_elevated_with_options`
  with the parameter string itself instead of an argument list. A non-empty `parameters` is
  converted to UTF-16 and passed verbatim as `lpParameters`, without argv splitting or quoting;
  an empty one passes `NULL`. It is strict UTF-8 with no NUL and at most `MAX_CMDLINE` = 32766
  UTF-16 code units (`InvalidInput("parameters ...")`). Everything else — `ShellExecuteExW`
  `runas` with no error UI, the working directory, the sliced wait, `Cancelled`, `Timeout`,
  `NotFound(exe_path)`, the exit code and the process handle closed on every exit — is the same
  code path as `run_elevated_with_options`. No new library.

### v0.4.0

Service names are required, contain neither slash nor backslash and take at most
`MAX_SERVICE_NAME` (256) UTF-16 units. Display names have the same length limit.
All strings must be valid UTF-8 without NUL. Off Windows these calls validate text
and return `Unsupported` before any system call.

- `service_install_or_update(cfg: ServiceConfig)` creates a standalone LocalSystem service
  or reconfigures an existing service to use LocalSystem without stopping it. Supply
  `name`, `display_name`, `description`, `bin_path`, `dacl_sddl` and `demand_start`.
  The required `bin_path` is the entire command line (up to 32766 units). Use a trusted
  executable and quote its absolute path if it contains spaces. Set `demand_start` for
  manual start, otherwise startup is automatic. Empty display name, description and
  DACL leave existing values unchanged or use defaults on creation. Description and
  SDDL each take up to 32767 units. Windows parses nonempty SDDL and rejects an absent
  or null DACL before opening SCM. Only the DACL is applied. Choose permissions appropriate
  for a privileged service. A new service receives its DACL before its description.
  Failure of either step triggers deletion. Updates apply configuration, description,
  then permissions and can leave earlier changes in effect on error.
- `service_query_status(name)` reads one `ServiceWaitResult`. Its `state` is a Win32
  service state (`SERVICE_STOPPED`, `SERVICE_START_PENDING`, `SERVICE_STOP_PENDING`,
  `SERVICE_RUNNING`, `SERVICE_CONTINUE_PENDING`, `SERVICE_PAUSE_PENDING` or `SERVICE_PAUSED`).
  `win32_exit_code` and `service_exit_code` retain the signed 32-bit bit patterns.
  `completed` means the service has stopped.
- `service_start_and_wait(name, timeout_ms)` starts the service or joins one already
  running. It queries immediately and waits for completion in slices of at most 50 ms.
  Zero queries once, negative waits indefinitely, and expiry returns the last status
  with `completed` false. `service_delete(name, stop_timeout_ms)` requests stop, waits
  with the same limits and marks the service for deletion even on timeout. These limits
  bound polling, not the duration of individual SCM calls. Missing services return
  `NotFound(name)` on query, start and delete.
- `ServiceSession::start(name)` hosts one service per process. The native dispatcher
  and its callbacks stay in C. Startup waits for either the running report or dispatcher
  exit. A launch outside SCM returns `OsError(1063, ..)`. Poll `.stop_requested()`
  for STOP or SHUTDOWN and call `.finish(service_exit_code)` once, including on errors.
  The first stop reports STOP_PENDING with a 15 s hint. Finish drains readers, signals
  completion and joins outside the locks. A nonzero exit reports Win32 code 1066 and
  the supplied service code. The status lock prevents STOP_PENDING after STOPPED.
  The private handle uses one generation-checked slot with the same 47-bit generation,
  closing flag and in-flight count as a named mutex. Exhaustion retires the slot.
  A finished handle reads false and a second finish returns `InvalidInput`.
- `ensure_managed_parent_dir(path)` creates a directory with
  `O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200af;;;AU)(A;OICIIO;FA;;;CO)`.
  SYSTEM and Administrators inherit full access, Authenticated Users can create children
  without delete rights, and CREATOR OWNER applies only to descendants. New and existing
  directories both undergo the single-handle `ManagedParent` check.
- `grant_app_container_read_exec(path)` (after 0.4.1) grants `ALL APPLICATION PACKAGES`
  (`S-1-15-2-1`) and `ALL RESTRICTED APPLICATION PACKAGES` (`S-1-15-2-2`)
  `FILE_GENERIC_READ | FILE_GENERIC_EXECUTE` (with `OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE`
  on directories) to `path` and, for directories, recursively to every subdirectory and file below
  it via native `advapi32.dll` (`GetSecurityInfo` / `SetEntriesInAclW` / `SetSecurityInfo`, no
  `icacls.exe` subprocess). A read-only pre-scan validates the whole tree before writing any DACL;
  every object is opened with `FILE_FLAG_OPEN_REPARSE_POINT` and verified via
  `GetFileInformationByHandle` and `GetFinalPathNameByHandleW` against its expected canonical path
  (both during pre-scan and immediately before `SetSecurityInfo`), so any reparse point (root or
  descendant) or parent-directory redirection fails closed with `ReparsePoint` without following or
  modifying its target, and any NULL DACL fails closed with `UnsafeAcl`. Existing ACEs for other
  principals (such as SYSTEM and Administrators) and DACL protection are preserved while merging
  `RX` grants for `S-1-15-2-1` / `S-1-15-2-2`, keeping the result compatible with
  `verify_path_security(..., NonAdminReadExec)`.

## Safety model

- **Verified identity, no TOCTOU**: the signer certificate is taken from the `WinVerifyTrust`
  state data of the verification itself (`WTHelperProvDataFromStateData` →
  `WTHelperGetProvSignerFromChain` → `WTHelperGetProvCertFromChain`) before
  `WTD_STATEACTION_CLOSE`, which runs on every exit; the path is never reopened.
- **One validator**: every text argument goes through `pion_win_ops_check_text` (strict UTF-8:
  no overlong forms, surrogates or values above U+10FFFF; no NUL; length in UTF-16 code units) on
  every platform before anything else, so non-Windows targets refuse exactly what Windows would
  and then return `Unsupported` with no side effect.
- **Status classification**: `pion_win_ops_classify_wvt` maps the `WinVerifyTrust` status and the
  last error read right after it (pure, tested on every platform); `pion_win_ops_is_verified_timestamp`
  decides what counts as a timestamp.
- **Output text**: certificate names are read with two-call `CertGetNameStringW` /
  `CertNameToStrW` (never truncated) and converted strictly to UTF-8 (lone surrogates and NUL
  refused, 64 KiB per field, longer names refused before conversion); the record crosses the FFI as `tag:u8 len:u32le value` entries,
  decoded strictly on the Pion side and freed with `pion_win_ops_free` right after the copy.
- **Named mutexes**: a mutex has a `priv handle` pointing to an entry of a 47-bit
  generation-checked table (`generation << 17 | closing << 16 | inflight` per slot, as in
  `fs_ops`; slots retired instead of wrapping its generation): it cannot be forged, a released or
  stale copy is refused, and `release` checks the handle and the owning thread under the table
  lock before setting `closing`, drains in-flight pins, then calls `ReleaseMutex` + `CloseHandle`
  (mutex and owner thread handles) outside every lock. The held `SYNCHRONIZE` thread handle is
  checked first to tell whether the owner has exited, and the thread ids are compared only while
  it is still alive (a thread id is unique while its thread runs), so a later thread that got the
  same id after the owner ended never passes the check; an entry whose owner has ended is reclaimed with `CloseHandle` only
  (the kernel has already abandoned the mutex; `ReleaseMutex` is never called for it).
- **No TOCTOU in path checks**: one handle, opened with `FILE_FLAG_OPEN_REPARSE_POINT`, answers
  every question; the path is never reopened. Every OS resource (`CloseHandle`, `LocalFree` of the
  security descriptor and SID strings, `CoTaskMemFree`, `RegCloseKey`) is released on every exit.
- **COM / security boundaries**: only the v0.3 shortcut functions and `shell_open` initialize
  COM, always balanced on the calling thread as above (`SHGetKnownFolderPath`, `SHChangeNotify`,
  `IsUserAnAdmin` and `run_elevated` do not initialize it). Nothing here elevates by itself: writing
  `HKLM`, `delay_until_reboot` moves and `ensure_admin_only_dir` need an elevated administrator and
  fail with `OsError` (e.g. `ERROR_ACCESS_DENIED`) otherwise. `verify_path_security` answers for
  the object it opened at that moment; it does not lock it against later changes by an
  administrator.

## Testing

Service tests never contact SCM or start a real dispatcher. The POSIX C test build
uses a pthread dispatcher to exercise startup failure, concurrent readers, STOP and
SHUTDOWN racing finish, exit reports, handle reuse and retirement. Production builds
off Windows carry no dispatcher, handle table or pthread dependency.

`native/pion_win_ops_test.c` (`sh scripts/c-suite.sh win_ops`: `-O2 -Werror`, ASan + UBSan, TSan)
checks the SHA-1 / SHA-256 vectors (FIPS 180-4 / RFC 3174 and every padding boundary), every
Unicode scalar value through both converters plus overlong / surrogate / truncated / NUL input,
quoting against a reference C runtime splitter on 20,000 random argument lists, the signer
record encoder (issuer digest included) and TLV walker, every branch of the `WinVerifyTrust`
classifier and the timestamp predicate, the v0.2 pure decisions (final paths, DOS devices,
administrator SIDs, every policy against every access bit, CREATOR OWNER, deny / unknown ACE
types, volume GUID roots, raw `REG_SZ` decoding at and past its 1 MiB / 524287-unit limits, odd
byte counts, inner NULs and lone surrogates), validation of every OS entry point (only refusals
made before any OS call run on Windows; calls that pass validation are compiled only elsewhere,
where they answer `Unsupported`, so the test has no side effect on a Windows host), the named
mutex table through test hooks compiled
only with `-DPION_WIN_OPS_TESTING` (forged, stale and double releases, a release from another
thread that leaves the mutex releasable by its owner, a release waiting for in-flight pins, slot
reuse with the next generation, retirement at the last generation, a full table, owners that end
without releasing — refused even for the same thread id, reclaimed with both handles closed and
no `ReleaseMutex`, 3072 such registrations never exhausting the 1024 slots — and 8 owners racing
with full-table sweeps under TSan), the v0.3 pure pieces (`pion_win_ops_is_missing_hr`, every
`ShellExecuteW` result class, the shortcut record round trip — negative and extreme icon indexes,
32767 three-byte units at the limit — and its refusals) and validation of the v0.3 entry points
(again compiled past validation only off Windows: no process, shortcut, shell verb or message box),
the v0.3.1 `run_elevated_raw` refusals (empty / NUL / invalid UTF-8 / one unit over the limit, ASCII
and surrogate pairs, checked in the order `exe`, parameters, `dir`) with valid parameter strings —
empty, raw quotes, spaces and backslashes, exactly 32766 units — answering `Unsupported` off
Windows only, the managed parent ACE masks, and 8 threads running the pure functions at once. `win_ops_test.pion` covers the Pion
API and every new error message (all assertions hold under `--release`), and `e2e/threads` races 8
threads of quoting round trips and v0.1 through v0.4 validation (on Windows each thread also
takes and releases its own named mutex and makes only harmless v0.3 reads: the raw command line,
the system directory and a missing shortcut; `spawn_raw_cmdline` is only called with arguments
it refuses before any OS call, never with a valid path a placed file could turn into a process,
and `run_elevated_raw_with_options` likewise, never reaching a UAC prompt). `win_ops_test.pion` also packs
shortcut records with the C bridge and decodes them in Pion. None of them verifies a real file, elevates, starts a process, writes a shortcut, opens a shell
verb, shows a message box, takes a real mutex off Windows or touches the registry. On Windows CI
(`scripts/ci-windows.sh`), the standalone `native/pion_win_ops_win_test.c` exercises
`ensure_admin_only_dir`, `grant_app_container_read_exec`, and `verify_path_security` inside an
isolated `%TEMP%` directory (cleaned up via `atexit`), covering nested directories/files,
`S-1-15-2-1` / `S-1-15-2-2` `(OI)(CI)(RX)` DACL inspection, preserved SYSTEM/Administrators ACEs,
idempotency, inheritance, missing paths, NULL DACL refusal, and root/nested symlink and NTFS
junction rejection against unprotected targets. The Windows branch is compiled and linked with
`x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -shared ... -lwintrust -lcrypt32 -lshell32 -ladvapi32 -lole32 -luser32 -Wl,--no-undefined`
(and `native/pion_win_ops_test.c` with `-DPION_WIN_OPS_TESTING` into a test executable).
