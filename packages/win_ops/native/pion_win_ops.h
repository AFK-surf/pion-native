#ifndef PION_NATIVE_WIN_OPS_H
#define PION_NATIVE_WIN_OPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge to two Windows OS primitives, stateless (no handle table, no global
// state: every call acquires what it needs and releases it before returning):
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

// Fields named by an INVALID_INPUT reason (`field * 16 + kind`).
#define PION_WIN_OPS_FIELD_PATH 1
#define PION_WIN_OPS_FIELD_EXE 2
#define PION_WIN_OPS_FIELD_ARGS 3
#define PION_WIN_OPS_FIELD_DIR 4
#define PION_WIN_OPS_FIELD_RECORD 5

#define PION_WIN_OPS_BAD_EMPTY 1
#define PION_WIN_OPS_BAD_NUL 2
#define PION_WIN_OPS_BAD_UTF8 3
#define PION_WIN_OPS_BAD_TOO_LONG 4
#define PION_WIN_OPS_BAD_FORMAT 5

// Longest path, program, working directory or quoted argument string, in UTF-16 code units
// without the terminator (the Win32 limit of an extended-length path and of a command line).
#define PION_WIN_OPS_MAX_UTF16 32767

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

// Signer record (TLV): repeated `tag:u8 len:u32le value[len]`, each tag exactly once, in order.
#define PION_WIN_OPS_TAG_SHA1 1
#define PION_WIN_OPS_TAG_SHA256 2
#define PION_WIN_OPS_TAG_COMMON_NAME 3
#define PION_WIN_OPS_TAG_ORGANIZATION 4
#define PION_WIN_OPS_TAG_LOCALITY 5
#define PION_WIN_OPS_TAG_COUNTRY 6
#define PION_WIN_OPS_TAG_SUBJECT 7
#define PION_WIN_OPS_TAG_TIMESTAMPED 8
#define PION_WIN_OPS_TAG_COUNT 8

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
// five UTF-16 text fields (common name, organization, locality, country, subject; NULL = empty)
// and the timestamp flag. NULL with `*out_status` = INVALID_INPUT (`*out_reason` = RECORD * 16 +
// kind) when a field is not valid UTF-16, holds a NUL or exceeds PION_WIN_OPS_MAX_FIELD bytes, or
// NOMEM.
uint8_t *pion_win_ops_pack_signer(const uint8_t *cert, size_t cert_len, const uint16_t *const fields[5],
                                  const int64_t units[5], int32_t timestamped, int64_t *out_len, int32_t *out_status,
                                  int64_t *out_reason);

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

#ifdef __cplusplus
}
#endif

#endif
