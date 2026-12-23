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
//   PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION  the Apple data-protection keychain only
//       (macOS / iOS; BACKEND_UNAVAILABLE on other platforms or without the entitlement).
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
#define PION_KEYRING_BACKEND_APPLE_DATA_PROTECTION 2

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
#define PION_KEYRING_E_ALREADY_EXISTS      (-12) // migrate: the destination holds a different secret
#define PION_KEYRING_E_VERIFY_FAILED       (-13) // migrate: the written entry did not read back equal
#define PION_KEYRING_E_ROLLBACK_FAILED     (-14) // migrate: a failed step could not put the destination back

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

// 0 keeps the original cleanup behavior. KEEP leaves the login copy alone after a
// macOS data-protection write and acts like 0 on other stores. MIRROR requires the
// macOS system backend, both keychains and DEFAULT policy. If the login write fails
// after the data-protection write, the error is returned and the new DP value stays.
#define PION_KEYRING_SET_KEEP_LEGACY   1
#define PION_KEYRING_SET_MIRROR_LEGACY 2

int32_t pion_keyring_set_with_flags(int32_t backend, const char *root, int64_t root_len, const char *service,
                                    int64_t service_len, const char *account, int64_t account_len,
                                    const uint8_t *secret, int64_t secret_len, int32_t policy,
                                    const char *prompt, int64_t prompt_len, int32_t flags);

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

// ---- v0.2.0: legacy credentials and safe migration ---------------------------------------------
//
// A legacy source names a credential stored outside this keyring's namespace. Its locator is a
// sequence of `u32le key_len, key, u32le value_len, value` records (keys 1..=64 bytes, values
// 0..=65,536 bytes, no key twice, at most 64 records / 1 MiB):
//
//   PION_KEYRING_LEGACY_KEYRING          (every platform) an entry of this bridge in another
//       root, backend or under older names: `backend` ("0" system, "1" file), `root` (file),
//       `service`, `account`.
//   PION_KEYRING_LEGACY_LIBSECRET        (Linux / BSD) a Secret Service item through libsecret,
//       loaded with `dlopen("libsecret-1.so.0")` (no build-time dependency; BACKEND_UNAVAILABLE
//       without it): `schema` (optional; absent matches items of any schema,
//       `SECRET_SCHEMA_DONT_MATCH_NAME`), and one to 32 string attributes `attr.<name>`. Binary
//       secrets come through `secret_password_lookupv_binary_sync` (libsecret 0.19+), else the
//       text lookup. A locked collection may make the Secret Service ask its user to unlock it.
//   PION_KEYRING_LEGACY_DPAPI_FILE       (Windows) a file holding one `CryptProtectData` blob of
//       the current user: `path` (UTF-8), `entropy` (optional bytes). Unsealed with
//       `CRYPTPROTECT_UI_FORBIDDEN`; a reparse point or hard-linked file is ACCESS_DENIED.
//   PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN (macOS) a generic password of the file-based
//       (login) keychain, never the data-protection one: `service`, `account` (1..=255 bytes).
//       Read with `kSecUseAuthenticationUIFail`: an item that would need a prompt is
//       ACCESS_DENIED. A system-backend destination of a migration is then exactly one keychain
//       (`kSecUseDataProtectionKeychain` true, never the login fallback nor its clean-up of the
//       login copy); in a process without a data-protection keychain the destination is the
//       login keychain itself, and a source with the destination's names is that very item:
//       never rewritten, never removed (MIGRATED_SOURCE_KEPT).
//   PION_KEYRING_LEGACY_ANDROID_KEYSTORE (Android, JVM registered) an AES key under an Android
//       Keystore alias and its `AES/GCM/NoPadding` ciphertext in a file: `alias`, `path`
//       (absolute; `iv (12 bytes) || ciphertext || tag (16 bytes)`), `aad` (optional).
//
//   PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL (Windows) a generic Credential Manager entry:
//       exactly one key, `target`, containing the raw TargetName (1..=1024 UTF-8 bytes, no NUL).
//       A valid locator on another platform is BACKEND_UNAVAILABLE. An invalid locator is
//       INVALID_ARG everywhere. A target matching the system destination, ignoring case,
//       is INVALID_ARG for migration.
//
// A source a platform does not have is BACKEND_UNAVAILABLE. Reading never modifies the source.
#define PION_KEYRING_LEGACY_KEYRING              0
#define PION_KEYRING_LEGACY_LIBSECRET            1
#define PION_KEYRING_LEGACY_DPAPI_FILE           2
#define PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN 3
#define PION_KEYRING_LEGACY_ANDROID_KEYSTORE    4
#define PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL  5
#define PION_KEYRING_MAX_LEGACY_TARGET 1024

// `pion_keyring_migrate` flags.
#define PION_KEYRING_MIGRATE_DELETE_SOURCE 1 // remove the legacy credential once the copy verified
#define PION_KEYRING_MIGRATE_OVERWRITE     2 // replace a destination that holds another secret

// `pion_keyring_migrate` results (>= 1).
#define PION_KEYRING_MIGRATED                    1 // copied and verified; source kept (as asked)
#define PION_KEYRING_MIGRATED_SOURCE_REMOVED     2 // copied, verified, source removed
#define PION_KEYRING_MIGRATED_SOURCE_NOT_REMOVED 3 // copied and verified, but removing the source failed
#define PION_KEYRING_MIGRATED_SOURCE_KEPT        4 // copied and verified; the source deliberately kept: it is the
                                                   // destination entry itself (another spelling of its root),
                                                   // could not be proven independent, or changed meanwhile

// 0 when `source` can be read on this platform now, else BACKEND_UNAVAILABLE / INVALID_ARG.
int32_t pion_keyring_legacy_available(int32_t source);
// Reads a legacy credential (malloc'd, release with `pion_keyring_free`), like `pion_keyring_get`.
void *pion_keyring_legacy_read(int32_t source, const uint8_t *loc, int64_t loc_len, int64_t *out_len,
                               int32_t *out_status);
// Removes a legacy credential: 1 removed, 0 none, negative on error.
int32_t pion_keyring_legacy_delete(int32_t source, const uint8_t *loc, int64_t loc_len);
// Copies a legacy credential into (`backend`, `root`, `service`, `account`) with `policy`
// (`DEFAULT` or `WHEN_UNLOCKED_THIS_DEVICE_ONLY`: the copy is read back to verify it, which a
// policy needing a person for every read could not do without UI, so those are
// UNSUPPORTED_POLICY). Steps: read the source -> decode -> look at the destination (one holding a
// different secret is ALREADY_EXISTS unless OVERWRITE; one holding the same secret is not
// rewritten) -> write -> read back and compare (VERIFY_FAILED) -> with DELETE_SOURCE, remove the
// source — only when it is provably not the destination entry (same names: the root directories'
// device / inode, Windows volume / file index) and still holds the copied secret, compared under
// the source store's writer lock (file backends, Android records; the Keychain, Credential
// Manager, libsecret and DPAPI files are re-read and compared right before the removal), else it
// is kept (MIGRATED_SOURCE_KEPT). A failure at any step up to and including the verification
// returns a negative status, leaves the source untouched and puts the destination back as it was
// (a new entry removed, an overwritten one restored; when that restore itself fails,
// ROLLBACK_FAILED). Returns PION_KEYRING_MIGRATED* (>= 1). A source spelled exactly like the
// destination is INVALID_ARG. Re-running a migration whose source is still there gives the same
// result; once the source was removed it is NOT_FOUND and nothing changes.
int32_t pion_keyring_migrate(int32_t source, const uint8_t *loc, int64_t loc_len, int32_t backend, const char *root,
                             int64_t root_len, const char *service, int64_t service_len, const char *account,
                             int64_t account_len, int32_t policy, int32_t flags);

// Test hook: arms migration step `step` on the calling thread to fail once (1 read, 2 decode,
// 3 write, 4 verify, 5 removal of the source, 6 the rollback of the destination, 7 the source
// found changed at removal, 8 (keychain test double, until disarmed) every data-protection
// removal reports no data-protection keychain, 9 a fake login-keychain write,
// 10 a fake data-protection update of an existing item;
// several may be armed; 0 disarms all).
void pion_keyring_test_inject_fault(int32_t step);
// Test hook: `fn(arg)` runs once on the calling thread right before the next migration removes
// its source (to change the source in between, as a concurrent writer would); NULL disarms.
void pion_keyring_test_set_release_hook(void (*fn)(void *), void *arg);
// Test hook: restore attempts made by the last rollback on the calling thread (3 when every
// attempt failed).
int32_t pion_keyring_test_restore_attempts(void);
// Test double of the two macOS keychains a migration keeps apart (every platform; tests only,
// calling thread only): mode 1 = a data-protection and a login keychain, 2 = a login keychain only
// (an unentitled process), 0 = off (the real keychains on macOS, none elsewhere). While on, a
// system set, system migration destination and PION_KEYRING_LEGACY_MACOS_LOGIN_KEYCHAIN use it.
int32_t pion_keyring_test_fake_keychain(int32_t mode);
// Puts / reads an item of the double (`dp` 1 data-protection, 0 login). `get`: 1 found, 0 absent.
int32_t pion_keyring_test_fake_keychain_put(int32_t dp, const char *svc, int64_t sl, const char *acct, int64_t al,
                                            const uint8_t *sec, int64_t n);
int32_t pion_keyring_test_fake_keychain_get(int32_t dp, const char *svc, int64_t sl, const char *acct, int64_t al,
                                            uint8_t *out, int64_t cap, int64_t *len);

// Test hook: the 64-character lowercase hex entry name (plus NUL) of (`service`, `account`).
int32_t pion_keyring_entry_name(const char *service, int64_t service_len, const char *account, int64_t account_len,
                                char out[65]);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_KEYRING_H
