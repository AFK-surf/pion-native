#ifndef PION_NATIVE_KEYRING_H
#define PION_NATIVE_KEYRING_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge to the operating system's secret store, with no UI dependency.
//
// Two backends, chosen per call:
//
//   PION_KEYRING_BACKEND_SYSTEM  the platform store
//     - macOS / iOS: Security.framework generic-password items (`SecItemAdd` / `SecItemUpdate`
//       / `SecItemCopyMatching` / `SecItemDelete`). iOS and entitled macOS apps use the
//       data-protection keychain; an unentitled macOS process (no `keychain-access-groups` /
//       application identifier, e.g. an unsigned CLI) falls back to the login keychain for
//       `DEFAULT` only, and every other policy is `BACKEND_UNAVAILABLE` there.
//     - Windows: Credential Manager (`CredWriteW` / `CredReadW` / `CredDeleteW`, generic
//       credentials persisted per user and protected by DPAPI). Secrets above 2,560 bytes
//       (`CRED_MAX_CREDENTIAL_BLOB_SIZE`) are `QUOTA_EXCEEDED`.
//     - Android: an AES-256-GCM key per entry in the Android Keystore (JNI), the ciphertext in a
//       file-backend record under the directory the host registered. Needs
//       `pion_keyring_android_register_vm` and `pion_keyring_android_set_data_dir` first;
//       `BACKEND_UNAVAILABLE` until both happened.
//     - Linux and other POSIX: the file backend rooted at `$XDG_DATA_HOME/pion-keyring`
//       (absolute `XDG_DATA_HOME` only), else `$HOME/.local/share/pion-keyring`.
//   PION_KEYRING_BACKEND_FILE    the file backend rooted at an explicit directory (every
//       platform; deterministic, never touches the host keychain, used by tests and CI).
//
// File backend: `root` is created `0700` when missing and must be a directory owned by the
// effective user with no group / other permission bits, opened `O_DIRECTORY | O_NOFOLLOW`
// (`ACCESS_DENIED` otherwise). An entry lives in one file named by the lowercase hex SHA-256 of
// the length-prefixed `(service, account)` pair, so no name can traverse out of `root`, and the
// record repeats both names (checked on read). Writers hold an exclusive `flock` on `root` and
// publish through a random `O_CREAT | O_EXCL | O_NOFOLLOW` `0600` temporary: write, `fsync`,
// `rename`, `fsync(root)`; the replaced file is overwritten with zeros after the rename.
// `delete` unlinks the entry, then zeroes it through the descriptor it validated (only a file
// with no remaining name is ever zeroed). Readers take no lock: an entry opened
// `O_NOFOLLOW | O_NONBLOCK`, `fstat`-checked (regular, owned, `0600` at most, exactly one link)
// and re-checked after the read (`st_nlink == 0` means a writer replaced or deleted it: the
// reader then takes a shared `flock`, granted once that writer is done, and reads again), so a
// reader never returns a torn or zeroed secret. A symbolic link, hard
// link, FIFO or foreign-owned file in place of an entry is `ACCESS_DENIED`. Windows: the same
// layout under a directory that is not a reparse point, the secret sealed with DPAPI
// (`CryptProtectData`, current user, entropy = the entry name), `LockFileEx` on `root\.lock`
// for writers, replacement by one atomic `MoveFileExW(MOVEFILE_REPLACE_EXISTING |
// MOVEFILE_WRITE_THROUGH)` (the replaced, sealed record is not rewritten in place first, so a
// crash leaves the old or the new record), `delete` marks the entry delete-on-close and then
// zeroes it. Android records bind the entry name as AES-GCM additional authenticated data.
//
// Access policies (`PION_KEYRING_POLICY_*`) are never silently downgraded: a backend that
// cannot enforce one returns `UNSUPPORTED_POLICY` (or `BACKEND_UNAVAILABLE` when the backend
// could, but not in this process). The file backend supports `DEFAULT` only; Windows and
// Android v0.1 support `DEFAULT` and (Android, API 28+) `WHEN_UNLOCKED_THIS_DEVICE_ONLY`; the
// biometric policies are wired on Apple platforms (`SecAccessControlCreateWithFlags`) and
// reserved elsewhere (Windows Hello via `UserConsentVerifier` and Android `BiometricPrompt`
// need a host UI).
//
// Arguments cross the boundary as `(ptr, len)`; `service` and `account` are 1..=255 bytes of
// valid UTF-8 without NUL, `prompt` is 0..=1024 bytes of valid UTF-8 without NUL, a secret is
// 0..=65,536 arbitrary bytes. Secrets returned by `pion_keyring_get` are `malloc`'d and must be
// released with `pion_keyring_free(ptr, len)`, which zeroes them first. Every temporary copy of
// a secret this bridge makes is zeroed (`memset_s` / `explicit_bzero` / `SecureZeroMemory`)
// before it is freed. No secret byte ever reaches a log or an error string.
//
// Stateless: no handles. Every entry point is thread-safe.

#define PION_KEYRING_BACKEND_SYSTEM 0
#define PION_KEYRING_BACKEND_FILE   1

#define PION_KEYRING_POLICY_DEFAULT                        0
#define PION_KEYRING_POLICY_WHEN_UNLOCKED_THIS_DEVICE_ONLY 1
#define PION_KEYRING_POLICY_BIOMETRY_ANY                   2
#define PION_KEYRING_POLICY_BIOMETRY_CURRENT_SET           3
#define PION_KEYRING_POLICY_USER_PRESENCE                  4

#define PION_KEYRING_MAX_NAME   255
#define PION_KEYRING_MAX_PROMPT 1024
#define PION_KEYRING_MAX_SECRET 65536

// Status codes (0 or a positive value on success).
#define PION_KEYRING_OK                     0
#define PION_KEYRING_E_NOT_FOUND           (-1)  // no such entry (or root directory)
#define PION_KEYRING_E_INVALID_ARG         (-2)  // bad name / prompt / policy / backend / root
#define PION_KEYRING_E_ACCESS_DENIED       (-3)  // OS refused; locked keychain; link / foreign file
#define PION_KEYRING_E_AUTH_CANCELED       (-4)  // the user dismissed an authentication prompt
#define PION_KEYRING_E_AUTH_FAILED         (-5)  // authentication failed / key invalidated
#define PION_KEYRING_E_UNSUPPORTED_POLICY  (-6)  // this backend cannot enforce the policy
#define PION_KEYRING_E_BACKEND_UNAVAILABLE (-7)  // missing entitlement, no keychain, no JVM, ...
#define PION_KEYRING_E_QUOTA_EXCEEDED      (-8)  // secret too large; ENOSPC / EDQUOT
#define PION_KEYRING_E_NOMEM               (-9)  // allocation failure (never abort())
#define PION_KEYRING_E_IO                  (-10) // OS error: code in pion_keyring_last_os_error()
#define PION_KEYRING_E_INTERNAL            (-11) // corrupt record, unexpected platform failure

// Capability bits (`pion_keyring_capabilities`).
#define PION_KEYRING_CAP_AVAILABLE          1   // usable now (Android: registered)
#define PION_KEYRING_CAP_BIOMETRY           2   // biometric / user-presence policies are wired
#define PION_KEYRING_CAP_HARDWARE_ISOLATION 4   // keys live in a Secure Enclave / TEE
#define PION_KEYRING_CAP_PERSISTENT         8   // survives process restarts

// Stores `secret` under (`service`, `account`), replacing any previous value (and its policy).
// `prompt` is accepted for symmetry and ignored by `set`. `root` is used by the file backend
// only (NULL / 0 for the system backend).
int32_t pion_keyring_set(int32_t backend, const char *root, int64_t root_len, const char *service, int64_t service_len,
                         const char *account, int64_t account_len, const uint8_t *secret, int64_t secret_len,
                         int32_t policy, const char *prompt, int64_t prompt_len);

// The secret as a malloc'd buffer (non-NULL even when empty) with its length in `*out_len`,
// `*out_status = 0`; NULL with `*out_status = PION_KEYRING_E_NOT_FOUND` when there is no entry,
// or NULL with another negative status. `prompt` is shown by a biometric / user-presence
// authentication (Apple: `kSecUseOperationPrompt`; empty: the system default).
void *pion_keyring_get(int32_t backend, const char *root, int64_t root_len, const char *service, int64_t service_len,
                       const char *account, int64_t account_len, const char *prompt, int64_t prompt_len,
                       int64_t *out_len, int32_t *out_status);

// 1 when an entry was removed, 0 when there was none, negative on error. Never prompts.
int32_t pion_keyring_delete(int32_t backend, const char *root, int64_t root_len, const char *service,
                            int64_t service_len, const char *account, int64_t account_len);

// 1 when an entry exists, 0 when not, negative on error. Never reads the secret on Apple
// platforms (attributes only, authentication UI refused), in the file backend or on Android
// (`fstatat` of the record). Windows reads the credential to probe it (no prompt either way).
int32_t pion_keyring_exists(int32_t backend, const char *root, int64_t root_len, const char *service,
                            int64_t service_len, const char *account, int64_t account_len);

// 0 when `backend` can enforce `policy` on this platform, else `UNSUPPORTED_POLICY`,
// `BACKEND_UNAVAILABLE` or `INVALID_ARG`. Static: no I/O.
int32_t pion_keyring_policy_status(int32_t backend, int32_t policy);

// `PION_KEYRING_CAP_*` bits of `backend` on this platform (negative for an unknown backend).
int32_t pion_keyring_capabilities(int32_t backend);

// Static NUL-terminated backend name: "apple-keychain", "windows-credential-manager",
// "android-keystore", "file", "file-dpapi" (Windows file backend), or "" for an unknown one.
const char *pion_keyring_backend_name(int32_t backend);

// The OS error code (errno, GetLastError, OSStatus) behind the last PION_KEYRING_E_IO status
// returned on the calling thread.
int64_t pion_keyring_last_os_error(void);

// Zeroes `len` bytes at `p` in a way the compiler may not elide.
void pion_keyring_secure_zero(void *p, int64_t len);

// Zeroes then frees a buffer returned by `pion_keyring_get`.
void pion_keyring_free(void *p, int64_t len);

// Android host registration (no-ops returning INVALID_ARG on other platforms). `jvm` is the
// process `JavaVM *` (from `JNI_OnLoad` or `GetJavaVM`); `dir` an absolute app-private
// directory such as `Context.getNoBackupFilesDir()`, under which `pion-keyring/` is created.
int32_t pion_keyring_android_register_vm(void *jvm);
int32_t pion_keyring_android_set_data_dir(const char *dir, int64_t dir_len);

// Test hook: the 64-character lowercase hex entry name (plus NUL) of (`service`, `account`).
int32_t pion_keyring_entry_name(const char *service, int64_t service_len, const char *account, int64_t account_len,
                                char out[65]);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_KEYRING_H
