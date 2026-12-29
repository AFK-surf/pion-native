#ifndef PION_NATIVE_WIN_OPS_H
#define PION_NATIVE_WIN_OPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge to generic Windows OS primitives. Everything but named mutexes and service sessions is
// stateless (no global state: every call acquires what it needs and releases it before
// returning); named mutexes (v0.2.0) live in a 47-bit generation-checked handle table (see
// `pion_win_ops_mutex_try_acquire`).
//
//   - Authenticode verification of a PE file and the identity of its signer
//     (`pion_win_ops_verify_authenticode`): `WinVerifyTrust(WINTRUST_ACTION_GENERIC_VERIFY_V2)`
//     with no UI, then the leaf signing certificate taken from the verified state
//     (`WTHelperProvDataFromStateData` -> `WTHelperGetProvSignerFromChain` ->
//     `WTHelperGetProvCertFromChain`) before `WTD_STATEACTION_CLOSE`, so the identity is the one
//     that was verified (no second open of the path). `WTD_STATEACTION_CLOSE` runs on every exit.
//   - Running a program elevated through UAC and waiting for its exit code
//     (`pion_win_ops_run_elevated`): `ShellExecuteExW(lpVerb = "runas", SEE_MASK_NOCLOSEPROCESS |
//     SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC | SEE_MASK_UNICODE)`, `WaitForSingleObject`,
//     `GetExitCodeProcess`; the process handle is closed on every exit.
//
// Every other platform validates the arguments exactly as Windows does and returns
// `PION_WIN_OPS_E_UNSUPPORTED` with no side effect. The portable pieces (strict UTF-8 <-> UTF-16LE,
// SHA-1 / SHA-256, `CommandLineToArgvW` quoting, the signer record encoder) are exported so they
// are tested on every platform.
//
// Text crosses the FFI as `(ptr, len)` UTF-8 (no NUL terminator needed). Text is refused with
// `PION_WIN_OPS_E_INVALID_INPUT` when it is not valid UTF-8 (overlong forms, surrogates, code
// points above U+10FFFF, truncated sequences), holds a NUL, is empty where a value is required,
// or exceeds `PION_WIN_OPS_MAX_UTF16` UTF-16 code units. The reason is reported as
// `field * 16 + kind` (`PION_WIN_OPS_FIELD_*`, `PION_WIN_OPS_BAD_*`).
//
// Buffers returned by this bridge are `malloc`ed and released with `pion_win_ops_free`.

#define PION_WIN_OPS_OK 0
#define PION_WIN_OPS_E_UNSUPPORTED (-1)
#define PION_WIN_OPS_E_INVALID_INPUT (-2)
#define PION_WIN_OPS_E_NOT_FOUND (-3)
#define PION_WIN_OPS_E_CANCELLED (-4)
#define PION_WIN_OPS_E_TIMEOUT (-5)
#define PION_WIN_OPS_E_NOT_SIGNED (-6)
#define PION_WIN_OPS_E_UNTRUSTED (-7)
#define PION_WIN_OPS_E_OS (-8)
#define PION_WIN_OPS_E_NOMEM (-9)
// v0.2.0
#define PION_WIN_OPS_E_REPARSE_POINT (-10) // out[0] = PION_WIN_OPS_REPARSE_*
#define PION_WIN_OPS_E_UNSAFE_ACL (-11)    // out[0] = PION_WIN_OPS_ACL_*, out[1] = stage
#define PION_WIN_OPS_E_NON_LOCAL (-12)     // out[0] = PION_WIN_OPS_NONLOCAL_*, out[1] = drive type
#define PION_WIN_OPS_E_BAD_HANDLE (-13)    // a named mutex handle that is invalid or already released
#define PION_WIN_OPS_E_WRONG_THREAD (-14)  // a named mutex released by a thread that does not own it

// Fields named by an INVALID_INPUT reason (`field * 16 + kind`).
#define PION_WIN_OPS_FIELD_PATH 1
#define PION_WIN_OPS_FIELD_EXE 2
#define PION_WIN_OPS_FIELD_ARGS 3
#define PION_WIN_OPS_FIELD_DIR 4
#define PION_WIN_OPS_FIELD_RECORD 5
#define PION_WIN_OPS_FIELD_NAME 6     // named mutex name
#define PION_WIN_OPS_FIELD_SUBKEY 7   // registry subkey
#define PION_WIN_OPS_FIELD_VALUE 8    // registry value name
#define PION_WIN_OPS_FIELD_DATA 9     // registry string data / DWORD range
#define PION_WIN_OPS_FIELD_SRC 10     // move_file_ex source
#define PION_WIN_OPS_FIELD_DST 11     // move_file_ex destination
#define PION_WIN_OPS_FIELD_OPTION 12  // an enum code (folder, hive, policy), a pid or a flag combination

#define PION_WIN_OPS_BAD_EMPTY 1
#define PION_WIN_OPS_BAD_NUL 2
#define PION_WIN_OPS_BAD_UTF8 3
#define PION_WIN_OPS_BAD_TOO_LONG 4
#define PION_WIN_OPS_BAD_FORMAT 5
#define PION_WIN_OPS_BAD_RANGE 6 // a number or enum code out of range, or a refused combination

// Longest path, program, working directory or quoted argument string, in UTF-16 code units
// without the terminator (the Win32 limit of an extended-length path and of a command line).
#define PION_WIN_OPS_MAX_UTF16 32767

// Longest named mutex name, in UTF-16 code units without the terminator (MAX_PATH).
#define PION_WIN_OPS_MAX_MUTEX_NAME 260

// Largest registry string value read, in bytes (larger values are refused, never truncated).
#define PION_WIN_OPS_MAX_REG_BYTES (1024 * 1024)

// Longest signer text field after conversion to UTF-8, in bytes.
#define PION_WIN_OPS_MAX_FIELD 65536

// Win32 / Authenticode call that failed, reported with PION_WIN_OPS_E_OS (and E_NOT_FOUND).
#define PION_WIN_OPS_STAGE_SHELL_EXECUTE 1
#define PION_WIN_OPS_STAGE_NO_PROCESS 2
#define PION_WIN_OPS_STAGE_WAIT 3
#define PION_WIN_OPS_STAGE_EXIT_CODE 4
#define PION_WIN_OPS_STAGE_VERIFY 5
#define PION_WIN_OPS_STAGE_PROVIDER 6
#define PION_WIN_OPS_STAGE_CERT_NAME 7
#define PION_WIN_OPS_STAGE_CERT_TEXT 8
#define PION_WIN_OPS_STAGE_KNOWN_FOLDER 9
#define PION_WIN_OPS_STAGE_CREATE_MUTEX 10
#define PION_WIN_OPS_STAGE_WAIT_MUTEX 11
#define PION_WIN_OPS_STAGE_RELEASE_MUTEX 12
#define PION_WIN_OPS_STAGE_OPEN_PATH 13
#define PION_WIN_OPS_STAGE_FILE_INFO 14
#define PION_WIN_OPS_STAGE_FINAL_PATH 15
#define PION_WIN_OPS_STAGE_QUERY_DOS_DEVICE 16
#define PION_WIN_OPS_STAGE_SECURITY_INFO 17
#define PION_WIN_OPS_STAGE_ACL 18
#define PION_WIN_OPS_STAGE_SECURITY_DESCRIPTOR 19
#define PION_WIN_OPS_STAGE_CREATE_DIRECTORY 20
#define PION_WIN_OPS_STAGE_MOVE_FILE 21
#define PION_WIN_OPS_STAGE_REG_OPEN 22
#define PION_WIN_OPS_STAGE_REG_QUERY 23
#define PION_WIN_OPS_STAGE_REG_SET 24
#define PION_WIN_OPS_STAGE_REG_DELETE 25
#define PION_WIN_OPS_STAGE_OPEN_PROCESS 26
#define PION_WIN_OPS_STAGE_TABLE_FULL 27
#define PION_WIN_OPS_STAGE_OPEN_THREAD 28
#define PION_WIN_OPS_STAGE_VOLUME_PATH 29

// Signer record (TLV): repeated `tag:u8 len:u32le value[len]`, each tag exactly once, in order.
#define PION_WIN_OPS_TAG_SHA1 1
#define PION_WIN_OPS_TAG_SHA256 2
#define PION_WIN_OPS_TAG_COMMON_NAME 3
#define PION_WIN_OPS_TAG_ORGANIZATION 4
#define PION_WIN_OPS_TAG_LOCALITY 5
#define PION_WIN_OPS_TAG_COUNTRY 6
#define PION_WIN_OPS_TAG_SUBJECT 7
#define PION_WIN_OPS_TAG_TIMESTAMPED 8
#define PION_WIN_OPS_TAG_ISSUER_SHA256 9 // "" (chain of one) or 64 lowercase hex digits (v0.2.0)
#define PION_WIN_OPS_TAG_COUNT 9

// 1 on Windows, 0 elsewhere.
int32_t pion_win_ops_supported(void);

void pion_win_ops_free(void *p);

// Verifies the Authenticode signature of `path`. `check_revocation` = 0 sets
// `WTD_REVOKE_NONE` / `WTD_REVOCATION_CHECK_NONE`, otherwise `WTD_REVOKE_WHOLECHAIN` /
// `WTD_REVOCATION_CHECK_CHAIN`; `allow_network` = 0 adds `WTD_CACHE_ONLY_URL_RETRIEVAL`.
// On success returns the signer record (`*out_len` bytes), `*out_status` = 0 and `out[0]` = the
// `WinVerifyTrust` status (0). On failure returns NULL, `*out_status` < 0 and:
//   INVALID_INPUT: out[0] = reason;  NOT_SIGNED: out[0] = TRUST_E_NOSIGNATURE;
//   UNTRUSTED: out[0] = the `WinVerifyTrust` status (a `LONG`, sign-extended);
//   NOT_FOUND / OS: out[0] = the Win32 error or HRESULT, out[1] = the stage.
uint8_t *pion_win_ops_verify_authenticode(const uint8_t *path, int64_t path_len, int32_t check_revocation,
                                          int32_t allow_network, int64_t *out_len, int32_t *out_status,
                                          int64_t *out);

// Runs `exe` elevated ("runas") with the arguments of the `args` list (`len:u32le bytes[len]`
// repeated, quoted with `pion_win_ops_quote_args`), in `dir` (empty: the shell's default), with
// `SW_SHOWNORMAL` or `SW_HIDE`, and waits up to `timeout_ms` (< 0: forever; 0: a single check;
// waits longer than 0xFFFFFFFE ms are taken in slices, never turned into INFINITE). Returns 0
// with out[0] = the exit code (a DWORD, zero-extended), or < 0 with out[0] / out[1] as for
// `pion_win_ops_verify_authenticode`. CANCELLED: the user declined the UAC prompt
// (ERROR_CANCELLED). TIMEOUT: the program is still running (its handle is closed; it is not
// terminated).
int32_t pion_win_ops_run_elevated(const uint8_t *exe, int64_t exe_len, const uint8_t *args, int64_t args_len,
                                  const uint8_t *dir, int64_t dir_len, int64_t timeout_ms, int32_t show_window,
                                  int64_t *out);

// Quotes the `args` list (`len:u32le bytes[len]` repeated) into one command-line string that
// `CommandLineToArgvW` and the Microsoft C runtime split back into exactly those arguments:
// arguments with no space, tab, newline, vertical tab or quote (and not empty) are copied
// verbatim; others are wrapped in quotes, a quote is preceded by 2n+1 backslashes where n
// backslashes preceded it, backslashes before the closing quote are doubled. Arguments are joined
// by one space. Returns the UTF-8 string (`*out_len` bytes, NUL-terminated after them) or NULL
// with `*out_status` < 0 (`out_reason` = `PION_WIN_OPS_FIELD_ARGS * 16 + kind`).
uint8_t *pion_win_ops_quote_args(const uint8_t *args, int64_t args_len, int64_t *out_len, int32_t *out_status,
                                 int64_t *out_reason);

// Validates UTF-8 text: 0, or the PION_WIN_OPS_BAD_* kind. `required` refuses empty text;
// `max_utf16` bounds its length in UTF-16 code units.
int32_t pion_win_ops_check_text(const uint8_t *s, int64_t len, int32_t required, int64_t max_utf16);

// Strict UTF-8 -> UTF-16LE (host order). Returns a NUL-terminated buffer of `*out_units` code
// units (terminator excluded), or NULL with `*out_kind` = PION_WIN_OPS_BAD_* (0 = out of
// memory). Embedded NUL is refused.
uint16_t *pion_win_ops_utf8_to_utf16(const uint8_t *s, int64_t len, int64_t *out_units, int32_t *out_kind);

// Strict UTF-16 -> UTF-8 (unpaired surrogates refused). Returns a NUL-terminated buffer of
// `*out_len` bytes (terminator excluded), or NULL with `*out_kind` as above. Embedded NUL is
// refused.
uint8_t *pion_win_ops_utf16_to_utf8(const uint16_t *s, int64_t units, int64_t *out_len, int32_t *out_kind);

// FIPS 180-4 SHA-256 and RFC 3174 SHA-1 (one shot, reentrant).
void pion_win_ops_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void pion_win_ops_sha1(const uint8_t *data, size_t len, uint8_t out[20]);

// Builds a signer record from the DER certificate (hashed for tags 1 and 2, lowercase hex), the
// five UTF-16 text fields (common name, organization, locality, country, subject; NULL = empty),
// the timestamp flag and the DER issuer certificate (chain element 1; NULL / 0 = none: tag 9 is
// empty, otherwise its SHA-256 in lowercase hex). NULL with `*out_status` = INVALID_INPUT (`*out_reason` = RECORD * 16 +
// kind) when a field is not valid UTF-16, holds a NUL or exceeds PION_WIN_OPS_MAX_FIELD bytes, or
// NOMEM.
uint8_t *pion_win_ops_pack_signer(const uint8_t *cert, size_t cert_len, const uint16_t *const fields[5],
                                  const int64_t units[5], int32_t timestamped, const uint8_t *issuer_cert,
                                  size_t issuer_cert_len, int64_t *out_len, int32_t *out_status, int64_t *out_reason);

// `CRYPT_PROVIDER_SGNR::dwSignerType` of a timestamp countersigner (`SGNR_TYPE_TIMESTAMP`).
#define PION_WIN_OPS_SGNR_TYPE_TIMESTAMP 0x10u

// 1 when a countersigner counts as a verified timestamp: `dwSignerType == SGNR_TYPE_TIMESTAMP`
// (an unknown type, 0 included, does not count), `dwError == 0` and a non-empty certificate chain
// (`csCertChain > 0` and `pasCertChain != NULL`). Pure.
int32_t pion_win_ops_is_verified_timestamp(uint32_t signer_type, uint32_t error, uint32_t chain_len,
                                           int32_t has_chain);

// Classifies a failed or successful `WinVerifyTrust` status `st` (the LONG, any sign extension) and
// the thread's last error `le` read right after it, following the WinVerifyTrust contract:
//   st == 0: OK.
//   st == TRUST_E_NOSIGNATURE: NOT_SIGNED only when `le` is TRUST_E_NOSIGNATURE,
//     TRUST_E_SUBJECT_FORM_UNKNOWN or TRUST_E_PROVIDER_UNKNOWN; NOT_FOUND when `le` is
//     ERROR_FILE_NOT_FOUND / ERROR_PATH_NOT_FOUND (raw or HRESULT_FROM_WIN32); otherwise OS with
//     `le` (or `st` when `le` is 0), never a guessed NOT_SIGNED.
//   st a Win32 code (raw or HRESULT_FROM_WIN32): NOT_FOUND for codes 2 / 3, otherwise OS (code `st`).
//   st == CRYPT_E_FILE_ERROR: NOT_FOUND when `le` is 2 / 3 (code `le`), otherwise OS (code `st`).
//   any other status: UNTRUSTED (code `st`).
// Codes are 32-bit values sign-extended to 64 bits; `*out_stage` is PION_WIN_OPS_STAGE_VERIFY for
// NOT_FOUND / OS, else 0. Pure.
void pion_win_ops_classify_wvt(int64_t st, uint32_t le, int32_t *out_status, int64_t *out_code, int64_t *out_stage);

// Walks a TLV record: reads the entry at `*pos`, advances it. 1 = an entry, 0 = the end,
// -1 = truncated or overlong.
int32_t pion_win_ops_tlv_next(const uint8_t *buf, int64_t len, int64_t *pos, int32_t *tag, const uint8_t **val,
                              int64_t *val_len);

// ---------------------------------------------------------------------------------------------
// v0.2.0
// ---------------------------------------------------------------------------------------------
//
// Every entry point below validates its arguments on every platform first (same refusals,
// `out[0]` = `field * 16 + kind`), then returns `PION_WIN_OPS_E_UNSUPPORTED` off Windows with no
// side effect. Failures report `out[0]` = the Win32 error / HRESULT and `out[1]` = the stage unless
// stated otherwise. `out` always holds at least 2 values.

// `IsUserAnAdmin()`: 0 with out[0] = 0 / 1.
int32_t pion_win_ops_is_admin(int64_t *out);

// Known Folder codes (`SHGetKnownFolderPath`, local GUID copies).
#define PION_WIN_OPS_FOLDER_PROGRAM_FILES 0
#define PION_WIN_OPS_FOLDER_PROGRAM_FILES_X64 1
#define PION_WIN_OPS_FOLDER_PROGRAM_DATA 2
#define PION_WIN_OPS_FOLDER_LOCAL_APP_DATA 3
#define PION_WIN_OPS_FOLDER_PROFILE 4
#define PION_WIN_OPS_FOLDER_DESKTOP 5
#define PION_WIN_OPS_FOLDER_PROGRAMS 6
#define PION_WIN_OPS_FOLDER_COMMON_PROGRAMS 7
#define PION_WIN_OPS_FOLDER_PUBLIC_DESKTOP 8
#define PION_WIN_OPS_FOLDER_COUNT 9

// The path of a Known Folder as UTF-8 (`*out_len` bytes, NUL-terminated, release with
// `pion_win_ops_free`), or NULL with `*out_status` < 0. `CoTaskMemFree` runs on every exit.
uint8_t *pion_win_ops_known_folder(int32_t folder, int64_t *out_len, int32_t *out_status, int64_t *out);

// Named mutexes (`CreateMutexW` + `WaitForSingleObject(0)`), held through a 47-bit
// generation-checked handle table (`generation << 17 | closing << 16 | inflight` per slot, slots
// retired instead of wrapping). `name`: required, at most PION_WIN_OPS_MAX_MUTEX_NAME UTF-16 code
// units (`Global\` / `Local\` prefixes allowed).
// 0 with out[0] = the handle (> 0) when acquired (also WAIT_ABANDONED), out[0] = 0 when another
// owner holds it (the OS handle is closed again). The acquiring thread owns it: its slot keeps an
// `OpenThread(SYNCHRONIZE)` handle to that thread (OS with STAGE_OPEN_THREAD when it cannot be
// opened; the mutex is released and closed again): `release` first uses that retained handle to
// tell whether the owner has exited and compares thread ids only while it is still alive (a
// thread id is unique while its thread runs); the slot is reclaimed once the thread has ended
// (see release). A full table is first swept for such slots.
int32_t pion_win_ops_mutex_try_acquire(const uint8_t *name, int64_t name_len, int64_t *out);

// Releases a held mutex: BAD_HANDLE for an invalid / forged / released handle, and for one whose
// owner thread has ended (the slot is reclaimed: both OS handles closed, never `ReleaseMutex`,
// since the kernel abandoned the mutex), WRONG_THREAD
// (out[0] = ERROR_NOT_OWNER = 288) when called from another thread than the owner (the handle
// stays valid and the owner can still release it). Otherwise `closing` is set under the table
// lock, in-flight pins drain, and `ReleaseMutex` + `CloseHandle` run outside every lock.
int32_t pion_win_ops_mutex_release(int64_t handle, int64_t *out);

// Path security (single handle, no TOCTOU).
#define PION_WIN_OPS_POLICY_ADMIN_ONLY 0
#define PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC 1
#define PION_WIN_OPS_POLICY_MANAGED_PARENT 2

#define PION_WIN_OPS_MASK_NON_ADMIN_READ_EXEC 0xA01200A9u
#define PION_WIN_OPS_MASK_MANAGED_PARENT 0xA01201BFu

#define PION_WIN_OPS_ACE_ALLOWED 0u    // ACCESS_ALLOWED_ACE_TYPE
#define PION_WIN_OPS_ACE_DENIED 1u     // ACCESS_DENIED_ACE_TYPE
#define PION_WIN_OPS_ACE_INHERIT_ONLY 0x08u

// UNSAFE_ACL reasons (out[0]).
#define PION_WIN_OPS_ACL_OWNER 1            // no owner, or an owner that is not SYSTEM / Administrators / TrustedInstaller
#define PION_WIN_OPS_ACL_ACE_TYPE 2         // an ACE that is neither access-allowed nor access-denied
#define PION_WIN_OPS_ACL_NON_ADMIN_MASK 3   // a non-administrator allow ACE grants more than the policy allows
#define PION_WIN_OPS_ACL_CREATOR_OWNER 4    // CREATOR OWNER allowed on the object itself (not inherit-only)
#define PION_WIN_OPS_ACL_NO_DACL 5          // no DACL (everyone has full access)
#define PION_WIN_OPS_ACL_ACCESS_DENIED 6    // the security descriptor cannot be read
#define PION_WIN_OPS_ACL_MALFORMED 7        // a malformed ACE / SID, or NULL ACEs with a count

// REPARSE_POINT reasons (out[0]).
#define PION_WIN_OPS_REPARSE_LINK 1         // FILE_ATTRIBUTE_REPARSE_POINT (symbolic link, junction, mount point)
#define PION_WIN_OPS_REPARSE_NOT_DIRECTORY 2 // a directory was required

// NON_LOCAL reasons (out[0]).
#define PION_WIN_OPS_NONLOCAL_PATH 1        // the final path is not `\\?\X:\...` (UNC, volume GUID, ...)
#define PION_WIN_OPS_NONLOCAL_DRIVE_TYPE 2  // GetDriveTypeW != DRIVE_FIXED (out[1] = the type)
#define PION_WIN_OPS_NONLOCAL_REDIRECTOR 3  // QueryDosDeviceW names a network redirector

typedef struct pion_win_ops_ace_info {
    const char *sid;  // string SID ("S-1-5-32-544"); may be NULL for ACE types other than ALLOWED
    uint32_t type;    // ACE_HEADER.AceType
    uint32_t flags;   // ACE_HEADER.AceFlags
    uint32_t mask;    // ACCESS_MASK
} pion_win_ops_ace_info_t;

// 1 when `final_utf8` (a `GetFinalPathNameByHandleW(VOLUME_NAME_DOS)` result) is `\\?\X:\...` with an
// ASCII letter X (`out_drive` = `X:\` upper-case, NUL-terminated), 0 otherwise (UNC, volume GUID,
// device paths, too short). Pure.
int32_t pion_win_ops_is_local_final_path(const uint8_t *final_utf8, int64_t len, char out_drive[4]);

// Length of a volume GUID root `\\?\Volume{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}\`, in bytes.
#define PION_WIN_OPS_VOLUME_GUID_ROOT_LEN 49

// 1 when `guid_utf8` (a `GetFinalPathNameByHandleW(VOLUME_NAME_GUID)` result) starts with a volume
// GUID root: exactly `\\?\Volume{` + 8-4-4-4-12 hex digits + `}\` (49 bytes), and holds no NUL;
// `out_root` = those 49 bytes, NUL-terminated. 0 otherwise (`out_root` = ""). Pure.
int32_t pion_win_ops_extract_volume_guid_root(const uint8_t *guid_utf8, int64_t len, char out_root[64]);

// 1 when the first string of a `QueryDosDeviceW` result names a network redirector (case
// insensitive prefixes `\Device\Mup`, `\Device\LanmanRedirector`, `\Device\WebDavRedirector`,
// `\??\UNC\`). Pure.
int32_t pion_win_ops_is_network_dos_device(const uint8_t *dos_utf8, int64_t len);

// 1 for SYSTEM, Administrators and TrustedInstaller (case insensitive string SIDs). Pure.
int32_t pion_win_ops_is_admin_sid(const char *sid);

// Checks an owner and DACL against a policy: 0, or a PION_WIN_OPS_ACL_* reason. Pure.
int32_t pion_win_ops_check_acl_policy(const char *owner_sid, const pion_win_ops_ace_info_t *aces, size_t count,
                                      int32_t policy);

// Opens `path` once (`READ_CONTROL`, `FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS`)
// and checks through that handle: no reparse point, a directory when `require_dir`, a final
// path on a local fixed drive that no redirector serves (`VOLUME_NAME_DOS` drive letter:
// `GetDriveTypeW` + `QueryDosDeviceW`; and the same handle's `VOLUME_NAME_GUID` root, which no
// drive letter remapping can change: `GetDriveTypeW` again; both must pass), and the owner / DACL
// against `policy`.
int32_t pion_win_ops_verify_path_security(const uint8_t *path, int64_t path_len, int32_t require_dir,
                                          int32_t policy, int64_t *out);

// Creates `path` with owner Administrators and a protected DACL granting SYSTEM and
// Administrators full control (inherited), or takes an existing one; then verifies it with
// ADMIN_ONLY (an existing directory is never trusted unchecked).
int32_t pion_win_ops_ensure_admin_only_dir(const uint8_t *path, int64_t path_len, int64_t *out);

// `MoveFileExW`: `dst` empty only with `delay_until_reboot` (delete at reboot, never combined with
// `replace_existing`). Flags: DELAY_UNTIL_REBOOT or WRITE_THROUGH, plus REPLACE_EXISTING.
int32_t pion_win_ops_move_file_ex(const uint8_t *src, int64_t src_len, const uint8_t *dst, int64_t dst_len,
                                  int32_t replace_existing, int32_t delay_until_reboot, int64_t *out);

// Registry (`hive`: 0 = HKEY_LOCAL_MACHINE, 1 = HKEY_CURRENT_USER). `subkey` required, `name`
// "" = the default value. A missing key or value is NOT_FOUND.
#define PION_WIN_OPS_HIVE_LOCAL_MACHINE 0
#define PION_WIN_OPS_HIVE_CURRENT_USER 1

// REG_SZ / REG_EXPAND_SZ (not expanded) as UTF-8, at most PION_WIN_OPS_MAX_REG_BYTES (the read
// buffer never grows past it; larger values are OS with ERROR_MORE_DATA); other types, odd byte
// counts and text `pion_win_ops_decode_reg_sz` refuses are OS with ERROR_INVALID_DATA.
uint8_t *pion_win_ops_reg_get_string(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                     int64_t name_len, int64_t *out_len, int32_t *out_status, int64_t *out);
int32_t pion_win_ops_reg_set_string(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                    int64_t name_len, const uint8_t *value, int64_t value_len, int64_t *out);
// REG_DWORD (exactly 4 bytes): out[0] = the value, zero-extended.
int32_t pion_win_ops_reg_get_dword(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                   int64_t name_len, int64_t *out);
// Decodes raw REG_SZ data (`cb` bytes of UTF-16LE, any alignment): every trailing NUL unit is
// dropped, then the text goes through `pion_win_ops_utf16_to_utf8` (inner NUL and unpaired
// surrogates refused). NULL with `*out_kind` = BAD_TOO_LONG when `cb` > PION_WIN_OPS_MAX_REG_BYTES
// or more than PION_WIN_OPS_MAX_REG_BYTES / 2 - 1 units remain, BAD_FORMAT for an odd `cb`
// (never truncated), BAD_NUL / BAD_UTF8 from the conversion, 0 when out of memory. Pure.
uint8_t *pion_win_ops_decode_reg_sz(const uint8_t *raw, size_t cb, int64_t *out_len, int32_t *out_kind);

// `value` in 0..=0xFFFFFFFF.
int32_t pion_win_ops_reg_set_dword(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                   int64_t name_len, int64_t value, int64_t *out);
int32_t pion_win_ops_reg_delete_value(int32_t hive, const uint8_t *subkey, int64_t subkey_len, const uint8_t *name,
                                      int64_t name_len, int64_t *out);
// `RegDeleteTreeW(hive, subkey)`: `subkey` must be non-empty (a hive root is never deleted).
int32_t pion_win_ops_reg_delete_tree(int32_t hive, const uint8_t *subkey, int64_t subkey_len, int64_t *out);

// `SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL)`.
int32_t pion_win_ops_shell_notify_assoc_changed(int64_t *out);

// Waits for process `pid` (> 0) up to `timeout_ms` (< 0: forever, waits taken in slices of at
// most 0xFFFFFFFE ms): 0 with out[0] = the exit code (a DWORD, zero-extended), TIMEOUT while it
// still runs, NOT_FOUND when no such process can be opened (ERROR_INVALID_PARAMETER).
int32_t pion_win_ops_wait_pid_exit_code(int32_t pid, int64_t timeout_ms, int64_t *out);

// ---------------------------------------------------------------------------------------------
// v0.3.0
// ---------------------------------------------------------------------------------------------
//
// Same contract as v0.2.0: every entry point validates its arguments on every platform first,
// then returns `PION_WIN_OPS_E_UNSUPPORTED` off Windows with no side effect. Calls that need COM
// (`create_shortcut`, `read_shortcut`, `shell_open`) initialize it on the calling thread
// (`CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)`) and balance it with
// `CoUninitialize` after every COM object is released; a thread already in another apartment
// (`RPC_E_CHANGED_MODE`) is used as it is and never uninitialized.

// Fields named by an INVALID_INPUT reason (continued).
#define PION_WIN_OPS_FIELD_CMDLINE 13     // spawn_raw_cmdline command line
#define PION_WIN_OPS_FIELD_LNK_PATH 14    // shortcut (.lnk) path
#define PION_WIN_OPS_FIELD_TARGET 15      // shortcut target / shell_open target
#define PION_WIN_OPS_FIELD_WORK_DIR 16    // shortcut working directory
#define PION_WIN_OPS_FIELD_LNK_ARGS 17    // shortcut arguments
#define PION_WIN_OPS_FIELD_ICON_PATH 18   // shortcut icon path
#define PION_WIN_OPS_FIELD_AUMID 19       // shortcut AppUserModelID
#define PION_WIN_OPS_FIELD_DESCRIPTION 20 // shortcut description
#define PION_WIN_OPS_FIELD_TITLE 21       // message box title
#define PION_WIN_OPS_FIELD_BODY 22        // message box text

// Longest `lpCommandLine` of `CreateProcessW`, in UTF-16 code units without the terminator
// (32767 `wchar_t` with it).
#define PION_WIN_OPS_MAX_CMDLINE 32766

// Win32 / COM call that failed (continued).
#define PION_WIN_OPS_STAGE_CREATE_PROCESS 30
#define PION_WIN_OPS_STAGE_COM_INIT 31        // CoInitializeEx
#define PION_WIN_OPS_STAGE_SHELL_LINK 32      // CoCreateInstance(CLSID_ShellLink) / QueryInterface
#define PION_WIN_OPS_STAGE_SHORTCUT_SET 33    // IShellLinkW::Set*
#define PION_WIN_OPS_STAGE_SHORTCUT_SAVE 34   // IPersistFile::Save
#define PION_WIN_OPS_STAGE_SHORTCUT_LOAD 35   // IPersistFile::Load
#define PION_WIN_OPS_STAGE_SHORTCUT_GET 36    // IShellLinkW::Get*
#define PION_WIN_OPS_STAGE_PROPERTY_STORE 37  // IPropertyStore::SetValue / Commit / GetValue
#define PION_WIN_OPS_STAGE_FULL_PATH 38       // GetFullPathNameW
#define PION_WIN_OPS_STAGE_SHELL_OPEN 39      // ShellExecuteW("open")
#define PION_WIN_OPS_STAGE_MESSAGE_BOX 40     // MessageBoxW
#define PION_WIN_OPS_STAGE_SET_DLL_DIRS 41    // SetDefaultDllDirectories
#define PION_WIN_OPS_STAGE_SYSTEM_DIRECTORY 42 // GetSystemDirectoryW
#define PION_WIN_OPS_STAGE_COMMAND_LINE 43    // GetCommandLineW

// Shortcut record (TLV, `tag:u8 len:u32le value[len]`, each tag exactly once, in order).
#define PION_WIN_OPS_LNK_TARGET 1
#define PION_WIN_OPS_LNK_WORK_DIR 2
#define PION_WIN_OPS_LNK_ARGS 3
#define PION_WIN_OPS_LNK_ICON_PATH 4
#define PION_WIN_OPS_LNK_ICON_INDEX 5 // exactly 4 bytes: int32 little-endian
#define PION_WIN_OPS_LNK_AUMID 6
#define PION_WIN_OPS_LNK_DESCRIPTION 7
#define PION_WIN_OPS_LNK_TAG_COUNT 7

// `GetCommandLineW()` as UTF-8 (NULL from the OS reads as ""; strict conversion, never
// truncated). NULL with `*out_status` < 0 on failure.
uint8_t *pion_win_ops_raw_command_line(int64_t *out_len, int32_t *out_status, int64_t *out);

// `CreateProcessW(exe, cmdline, NULL, NULL, FALSE, 0, NULL, NULL, ..)`: `exe` is required (it is
// not searched on PATH), a non-empty `cmdline` is passed exactly as given (in a writable copy) as
// `lpCommandLine`; an empty one passes NULL, and Windows then uses `exe` as the command line. It
// holds at most PION_WIN_OPS_MAX_CMDLINE UTF-16 code units. The thread handle is
// closed at once. `wait_ms` <= 0 returns without waiting; > 0 waits on the process handle (slices
// of at most 0xFFFFFFFE ms, never INFINITE). `out` holds 3 values: 0 with out[0] = the process id,
// out[1] = 1 and out[2] = the exit code (a DWORD, zero-extended) when it exited within `wait_ms`,
// else out[1] = 0. Failures: out[0] = the Win32 error, out[1] = the stage (NOT_FOUND for a missing
// program). The process handle is closed on every exit; the process is never terminated.
int32_t pion_win_ops_spawn_raw_cmdline(const uint8_t *exe, int64_t exe_len, const uint8_t *cmdline,
                                       int64_t cmdline_len, int64_t wait_ms, int64_t *out);

// Writes a `.lnk` shortcut (`IShellLinkW` + `IPersistFile::Save(full path, TRUE)`, anything but
// S_OK is an error); `lnk_path` (made absolute with `GetFullPathNameW`) and `target` are
// required, every other text is optional ("" leaves it unset). A non-empty `aumid` is stored as
// `PKEY_AppUserModel_ID` (`VT_LPWSTR` from `CoTaskMemAlloc`, released by `PropVariantClear`,
// then `IPropertyStore::Commit`). Missing directories are NOT_FOUND.
int32_t pion_win_ops_create_shortcut(const uint8_t *lnk_path, int64_t lnk_path_len, const uint8_t *target,
                                     int64_t target_len, const uint8_t *work_dir, int64_t work_dir_len,
                                     const uint8_t *args, int64_t args_len, const uint8_t *icon_path,
                                     int64_t icon_path_len, int32_t icon_index, const uint8_t *aumid,
                                     int64_t aumid_len, const uint8_t *description, int64_t description_len,
                                     int64_t *out);

// Reads a `.lnk` shortcut (`IPersistFile::Load(full path, STGM_READ)`, then `GetPath(SLGP_RAWPATH)`
// / `GetWorkingDirectory` / `GetArguments` / `GetIconLocation` / `GetDescription` into a 32768-unit
// buffer and `PKEY_AppUserModel_ID` when it is a `VT_LPWSTR`, else ""; a property store that
// cannot be queried or read for any reason but E_NOINTERFACE is an error at STAGE_PROPERTY_STORE,
// see `pion_win_ops_classify_prop_store_hr`). Returns the shortcut record
// (see `pion_win_ops_pack_shortcut`) or NULL with `*out_status` < 0; a missing file (see
// `pion_win_ops_is_missing_hr`) is NOT_FOUND.
uint8_t *pion_win_ops_read_shortcut(const uint8_t *lnk_path, int64_t lnk_path_len, int64_t *out_len,
                                    int32_t *out_status, int64_t *out);

// Builds a shortcut record from six UTF-16 fields (target, working directory, arguments, icon
// path, AppUserModelID, description; NULL with 0 units = empty) and the icon index. NULL with
// `*out_status` = INVALID_INPUT (`*out_reason` = RECORD * 16 + kind) when a field holds a NUL or
// an unpaired surrogate or exceeds PION_WIN_OPS_MAX_UTF16 units, or NOMEM. Pure.
uint8_t *pion_win_ops_pack_shortcut(const uint16_t *const fields[6], const int64_t units[6], int32_t icon_index,
                                    int64_t *out_len, int32_t *out_status, int64_t *out_reason);

// 1 when a failed `HRESULT` / Win32 code means a missing file or directory: ERROR_FILE_NOT_FOUND /
// ERROR_PATH_NOT_FOUND (raw or HRESULT_FROM_WIN32), STG_E_FILENOTFOUND (0x80030002) or
// STG_E_PATHNOTFOUND (0x80030003). Pure.
int32_t pion_win_ops_is_missing_hr(uint32_t code);

// What `pion_win_ops_read_shortcut` does with the AppUserModelID property (non-negative results).
#define PION_WIN_OPS_PROP_STORE_EMPTY 0 // no value: ""
#define PION_WIN_OPS_PROP_STORE_READ 1  // a VT_LPWSTR with a string: read it

// Classifies the `IPropertyStore` read of `pion_win_ops_read_shortcut`: `qi_hr` is the result of
// `QueryInterface(IID_IPropertyStore)` and `has_store` whether it gave an interface; `get_hr`,
// `vt` and `has_str` (`pwszVal != NULL`) describe `GetValue(PKEY_AppUserModel_ID)` and are read
// only when the interface was obtained. E_NOINTERFACE is PROP_STORE_EMPTY (the link has no
// property store); any other failed `qi_hr` or `get_hr` is an error status (NOMEM for
// E_OUTOFMEMORY, NOT_FOUND for a missing file, else OS) with `*out_code` = that HRESULT
// sign-extended, and a success without an interface is OS with E_FAIL. A successful read is
// PROP_STORE_READ for a VT_LPWSTR with a string and PROP_STORE_EMPTY for VT_EMPTY or any other
// type. `*out_code` = 0 unless an error is returned. Pure.
int32_t pion_win_ops_classify_prop_store_hr(uint32_t qi_hr, int32_t has_store, uint32_t get_hr, uint32_t vt,
                                            int32_t has_str, int64_t *out_code);

// `ShellExecuteW(NULL, "open", target, NULL, NULL, SW_SHOWNORMAL)` (COM initialized as above).
int32_t pion_win_ops_shell_open(const uint8_t *target, int64_t target_len, int64_t *out);

// Classifies a `ShellExecuteW` result: > 32 OK; 2 / 3 (SE_ERR_FNF / SE_ERR_PNF) NOT_FOUND;
// 8 (SE_ERR_OOM) NOMEM; any other value <= 32 OS. `*out_code` = `rc` (0 for OK). Pure.
void pion_win_ops_classify_shell_execute(int64_t rc, int32_t *out_status, int64_t *out_code);

// `MessageBoxW(NULL, body, title, MB_OK | MB_ICONERROR)` (both may be empty); blocks until the
// user closes it.
int32_t pion_win_ops_message_box_error(const uint8_t *title, int64_t title_len, const uint8_t *body,
                                       int64_t body_len, int64_t *out);

// `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`, looked up in kernel32 at run time
// (OS with ERROR_PROC_NOT_FOUND when missing).
int32_t pion_win_ops_set_default_dll_directories_system32(int64_t *out);

// `GetSystemDirectoryW` grown until it fits, as UTF-8.
uint8_t *pion_win_ops_system_directory(int64_t *out_len, int32_t *out_status, int64_t *out);

// ---------------------------------------------------------------------------------------------
// v0.3.1
// ---------------------------------------------------------------------------------------------

// Field named by an INVALID_INPUT reason (continued).
#define PION_WIN_OPS_FIELD_PARAMETERS 23 // run_elevated_raw raw parameter string

// As `pion_win_ops_run_elevated`, but `params` is the raw parameter string itself, not a list:
// a non-empty one is converted to UTF-16 and passed verbatim as `lpParameters` (no argv splitting
// or quoting), an empty one passes NULL. It holds at most PION_WIN_OPS_MAX_CMDLINE UTF-16 code
// units (refused with `PION_WIN_OPS_FIELD_PARAMETERS * 16 + kind`). `exe`, `dir`, the wait, the
// window, the results and every exit path are those of `pion_win_ops_run_elevated`.
int32_t pion_win_ops_run_elevated_raw(const uint8_t *exe, int64_t exe_len, const uint8_t *params,
                                      int64_t params_len, const uint8_t *dir, int64_t dir_len, int64_t timeout_ms,
                                      int32_t show_window, int64_t *out);

// v0.4: Service Control Manager and managed directories.
#define PION_WIN_OPS_MAX_SERVICE_NAME 256
#define PION_WIN_OPS_FIELD_SERVICE_NAME 24
#define PION_WIN_OPS_FIELD_DISPLAY_NAME 25
#define PION_WIN_OPS_FIELD_BIN_PATH 26
#define PION_WIN_OPS_FIELD_DACL_SDDL 27
#define PION_WIN_OPS_FIELD_SESSION 28
#define PION_WIN_OPS_STAGE_SCM 44
#define PION_WIN_OPS_STAGE_SERVICE_DISPATCH 45
#define PION_WIN_OPS_STAGE_SERVICE_STATUS 46
#define PION_WIN_OPS_STAGE_SID 47
#define PION_WIN_OPS_STAGE_SET_ENTRIES_IN_ACL 48
#define PION_WIN_OPS_STAGE_SET_SECURITY_INFO 49
#define PION_WIN_OPS_STAGE_FIND_FILE 50

int32_t pion_win_ops_ensure_managed_parent_dir(const uint8_t *path, int64_t path_len, int64_t *out);
// Grants ALL APPLICATION PACKAGES (S-1-15-2-1) and ALL RESTRICTED APPLICATION PACKAGES
// (S-1-15-2-2) FILE_GENERIC_READ | FILE_GENERIC_EXECUTE (with OBJECT_INHERIT_ACE |
// CONTAINER_INHERIT_ACE on directories) on `path` and, if `path` is a directory, recursively on
// every subdirectory and file below it. Runs a read-only pre-scan of the whole tree before writing
// any DACL, opening every entry with FILE_FLAG_OPEN_REPARSE_POINT and verifying both
// GetFileInformationByHandle and GetFinalPathNameByHandleW against the expected canonical path
// (both during pre-scan and immediately before SetSecurityInfo): any symbolic link, junction,
// mount point, or parent-directory redirection fails closed with PION_WIN_OPS_E_REPARSE_POINT, and
// any NULL DACL fails closed with PION_WIN_OPS_E_UNSAFE_ACL (PION_WIN_OPS_ACL_NO_DACL). Existing
// ACEs for other principals (such as SYSTEM and Administrators) and DACL protection are preserved
// while merging RX grants for S-1-15-2-1 / S-1-15-2-2, keeping the result compatible with
// `pion_win_ops_verify_path_security(..., PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC)`.
int32_t pion_win_ops_grant_app_container_read_exec(const uint8_t *path, int64_t path_len, int64_t *out);
// Pure. Returns 0 or BAD_*.
int32_t pion_win_ops_check_service_name(const uint8_t *name, int64_t len);
int32_t pion_win_ops_service_install_or_update(const uint8_t *name, int64_t len, const uint8_t *display,
                                              int64_t display_len, const uint8_t *description, int64_t desc_len,
                                              const uint8_t *bin, int64_t bin_len, const uint8_t *sddl,
                                              int64_t sddl_len, int32_t demand, int64_t *out);
int32_t pion_win_ops_service_delete(const uint8_t *name, int64_t len, int64_t timeout, int64_t *out);
// These two take four output words: state, Win32 exit, service exit, stopped.
int32_t pion_win_ops_service_query_status(const uint8_t *name, int64_t len, int64_t *out);
int32_t pion_win_ops_service_start_and_wait(const uint8_t *name, int64_t len, int64_t timeout, int64_t *out);
int32_t pion_win_ops_service_session_start(const uint8_t *name, int64_t len, int64_t *out);
int32_t pion_win_ops_service_session_stop_requested(int64_t handle);
int32_t pion_win_ops_service_session_finish(int64_t handle, int32_t code, int64_t *out);

#if defined(PION_WIN_OPS_TESTING) && !defined(_WIN32)
typedef struct {
    uint32_t state, accepted, hint, checkpoint, win32, code;
} pion_win_ops_test_service_report_t;
int32_t pion_win_ops_test_service_start(int32_t failure, int64_t *out);
int32_t pion_win_ops_test_service_control(uint32_t control);
int32_t pion_win_ops_test_service_reports(pion_win_ops_test_service_report_t reports[3]);
void pion_win_ops_test_service_last_generation(void);
#endif

#ifdef PION_WIN_OPS_TESTING
// Test builds only (`scripts/c-suite.sh`): the named mutex handle table on every platform, with
// opaque fake OS handles and explicit thread ids.
int64_t pion_win_ops_test_mutex_register(uintptr_t os_handle, uint64_t owner_tid);
// Pins a handle (as an operation in flight would): 0 or BAD_HANDLE.
int32_t pion_win_ops_test_mutex_pin(int64_t handle);
void pion_win_ops_test_mutex_unpin(int64_t handle);
// Releases as thread `tid` through the production path (blocking until pins drain): 0 with
// `*out_os` = the OS handle released and closed; BAD_HANDLE (also when the owner thread has
// ended: the slot is reclaimed, both handles closed, no release); WRONG_THREAD.
int32_t pion_win_ops_test_mutex_release(int64_t handle, uint64_t tid, uintptr_t *out_os);
// Fake owner threads are their thread ids (< 4096): marks one ended (1) or alive (0); -1 when out
// of range. A slot whose owner has ended is reclaimed without a release.
int32_t pion_win_ops_test_mutex_set_thread_dead(uint64_t tid, int32_t dead);
// Totals over fake slots: out[0] = ReleaseMutex calls, out[1] = mutex handle closes,
// out[2] = thread handle closes.
void pion_win_ops_test_mutex_counters(uint64_t out[3]);
// Forces the generation counter of a slot (to test retirement); returns 0 or -1 for a bad index.
int32_t pion_win_ops_test_mutex_set_slot_gen(uint32_t slot, uint64_t gen);
#define PION_WIN_OPS_MUTEX_SLOTS_FOR_TESTS 1024u
#endif

#ifdef __cplusplus
}
#endif

#endif
