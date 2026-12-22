// Standalone Windows test. Redirect only the Credential Manager calls, keeping the real
// UTF-16 conversion and case-insensitive comparison. No call can reach host credentials.
#include <windows.h>
#include <wincred.h>

static BOOL test_cred_read(LPCWSTR target, DWORD type, DWORD flags, PCREDENTIALW *out);
static BOOL test_cred_write(PCREDENTIALW credential, DWORD flags);
static BOOL test_cred_delete(LPCWSTR target, DWORD type, DWORD flags);
static void test_cred_free(PVOID credential);
#define CredReadW test_cred_read
#define CredWriteW test_cred_write
#define CredDeleteW test_cred_delete
#define CredFree test_cred_free
#include "pion_keyring.c"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static const wchar_t old_target[] = L"older/\x76ee\x6807";
static const wchar_t new_target[] = L"3:svc:acct";
static int old_present = 1;
static int new_present;
static unsigned reads, frees, writes, deletes;
static CREDENTIALW result;
static BYTE old_blob[] = {0x12, 0x00, 0x34};
static BYTE read_blob[sizeof old_blob];
static DWORD old_size;

static BOOL test_cred_read(LPCWSTR target, DWORD type, DWORD flags, PCREDENTIALW *out) {
    CHECK(type == CRED_TYPE_GENERIC && flags == 0);
    ++reads;
    if ((old_present && wcscmp(target, old_target) == 0) || (new_present && wcscmp(target, new_target) == 0)) {
        memset(&result, 0, sizeof result);
        if (wcscmp(target, old_target) == 0 && old_size != 0) {
            memcpy(read_blob, old_blob, old_size);
            result.CredentialBlob = read_blob;
            result.CredentialBlobSize = old_size;
        }
        *out = &result;
        return TRUE;
    }
    SetLastError(ERROR_NOT_FOUND);
    return FALSE;
}

static BOOL test_cred_write(PCREDENTIALW credential, DWORD flags) {
    CHECK(flags == 0 && credential->Type == CRED_TYPE_GENERIC && wcscmp(credential->TargetName, new_target) == 0);
    CHECK(credential->CredentialBlobSize == 0);
    ++writes;
    new_present = 1;
    return TRUE;
}

static BOOL test_cred_delete(LPCWSTR target, DWORD type, DWORD flags) {
    CHECK(type == CRED_TYPE_GENERIC && flags == 0 && wcscmp(target, old_target) == 0);
    ++deletes;
    if (!old_present) {
        SetLastError(ERROR_NOT_FOUND);
        return FALSE;
    }
    old_present = 0;
    return TRUE;
}

static void test_cred_free(PVOID credential) {
    CHECK(credential == &result);
    for (DWORD i = 0; i < result.CredentialBlobSize; ++i) {
        CHECK(result.CredentialBlob[i] == 0);
    }
    ++frees;
}

int main(void) {
    const int32_t source = PION_KEYRING_LEGACY_WINDOWS_CREDENTIAL;
    const int32_t system = PION_KEYRING_BACKEND_SYSTEM;
    const int32_t policy = PION_KEYRING_POLICY_DEFAULT;
    const uint8_t loc[] = "\x06\0\0\0target\x0c\0\0\0older/\xe7\x9b\xae\xe6\xa0\x87";
    const uint8_t collision[] = "\x06\0\0\0target\x0a\0\0\x00" "3:SVC:AcCt";
    CHECK(pion_keyring_legacy_available(source) == 0);
    int64_t n;
    int32_t st;
    CHECK(pion_keyring_legacy_read(source, loc, 14, &n, &st) == NULL && st == PION_KEYRING_E_INVALID_ARG);
    CHECK(pion_keyring_migrate(source, collision, sizeof collision - 1, system, NULL, 0,
                               "svc", 3, "acct", 4, policy, PION_KEYRING_MIGRATE_DELETE_SOURCE)
          == PION_KEYRING_E_INVALID_ARG);
    CHECK(reads == 0 && writes == 0 && deletes == 0);

    old_size = sizeof old_blob;
    void *secret = pion_keyring_legacy_read(source, loc, sizeof loc - 1, &n, &st);
    CHECK(secret != NULL && st == 0 && n == (int64_t)sizeof old_blob && memcmp(secret, old_blob, sizeof old_blob) == 0);
    CHECK(frees == 1);
    pion_keyring_free(secret, n);

    old_size = 0;
    secret = pion_keyring_legacy_read(source, loc, sizeof loc - 1, &n, &st);
    CHECK(secret != NULL && st == 0 && n == 0 && frees == 2);
    pion_keyring_free(secret, n);

    CHECK(pion_keyring_migrate(source, loc, sizeof loc - 1, system, NULL, 0, "svc", 3, "acct", 4, policy, 0)
          == PION_KEYRING_MIGRATED);
    CHECK(old_present && new_present && writes == 1 && deletes == 0);

    CHECK(pion_keyring_migrate(source, loc, sizeof loc - 1, system, NULL, 0,
                               "svc", 3, "acct", 4, policy, PION_KEYRING_MIGRATE_DELETE_SOURCE)
          == PION_KEYRING_MIGRATED_SOURCE_REMOVED);
    CHECK(!old_present && new_present && writes == 1 && deletes == 1);
    CHECK(pion_keyring_legacy_delete(source, loc, sizeof loc - 1) == 0);
    puts("keyring Windows Credential Manager stub: ok");
    return 0;
}
