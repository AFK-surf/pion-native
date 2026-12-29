// Standalone Windows C11 integration test for `packages/win_ops`.
// Runs in `scripts/ci-windows.sh` on real Windows (elevated GitHub Actions runner) with no POSIX
// dependencies. Exercises `grant_app_container_read_exec` end-to-end against `ensure_admin_only_dir`
// and `verify_path_security(..., NonAdminReadExec)`, verifies `S-1-15-2-1` and `S-1-15-2-2`
// `(OI)(CI)(RX)` ACEs and preserved SYSTEM / Administrators permissions, checks idempotency and
// inheritance on newly created files, and verifies missing paths, NULL DACLs, and root/nested
// reparse points (both directory symlinks and NTFS junctions pointing to unprotected trees with
// child files) fail closed before writing any DACL.

#if !defined(_WIN32)
#error "pion_win_ops_win_test.c is Windows-only"
#endif

#if !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601
#endif

#include "pion_win_ops.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(cond)                                                                              \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "pion_win_ops_win_test FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define REQUIRE_ST(expr, want, out_arr)                                                                      \
    do {                                                                                                     \
        int32_t got_st_ = (expr);                                                                            \
        if (got_st_ != (want)) {                                                                             \
            fprintf(stderr, "pion_win_ops_win_test FAIL at %s:%d: %s got=%d want=%d out=(%lld, %lld)\n",     \
                    __FILE__, __LINE__, #expr, (int)got_st_, (int)(want), (long long)(out_arr)[0],           \
                    (long long)(out_arr)[1]);                                                                \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static wchar_t g_cleanup_root[512];

static int utf16_to_utf8_buf(const wchar_t *w, char *dst, size_t dst_cap) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, dst, (int)dst_cap, NULL, NULL);
    return n > 0 ? n - 1 : -1;
}

// Creates a subdirectory owned by Administrators (`O:BA`) with no explicit DACL so it inherits its
// parent's DACL (matching a LocalSystem service creating children on Windows Server where a user
// admin account's default TokenOwner is the user SID rather than S-1-5-32-544).
static void create_admin_owned_dir(const wchar_t *path) {
    PSECURITY_DESCRIPTOR sd = NULL;
    REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BA", SDDL_REVISION_1, &sd, NULL) != 0);
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    BOOL ok = CreateDirectoryW(path, &sa);
    LocalFree(sd);
    REQUIRE(ok != 0);
}

static void create_admin_owned_file(const wchar_t *path) {
    PSECURITY_DESCRIPTOR sd = NULL;
    REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BA", SDDL_REVISION_1, &sd, NULL) != 0);
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(sd);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    CloseHandle(h);
}

static void create_plain_file(const wchar_t *path) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    CloseHandle(h);
}

static void create_dir_symlink(const wchar_t *link_path, const wchar_t *target_path) {
    // 0x2 = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE (Windows 10 Developer Mode); fall back to
    // SYMBOLIC_LINK_FLAG_DIRECTORY alone on elevated runners / older builds.
    if (!CreateSymbolicLinkW(link_path, target_path, SYMBOLIC_LINK_FLAG_DIRECTORY | 0x2)) {
        REQUIRE(CreateSymbolicLinkW(link_path, target_path, SYMBOLIC_LINK_FLAG_DIRECTORY) != 0);
    }
}

typedef struct {
    DWORD ReparseTag;
    WORD ReparseDataLength;
    WORD Reserved;
    WORD SubstituteNameOffset;
    WORD SubstituteNameLength;
    WORD PrintNameOffset;
    WORD PrintNameLength;
    WCHAR PathBuffer[1];
} test_mount_point_reparse_t;

// Creates a genuine NTFS directory junction (IO_REPARSE_TAG_MOUNT_POINT) via FSCTL_SET_REPARSE_POINT.
static void create_dir_junction(const wchar_t *junction_path, const wchar_t *target_path) {
    REQUIRE(CreateDirectoryW(junction_path, NULL) != 0);
    HANDLE h = CreateFileW(junction_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    REQUIRE(h != INVALID_HANDLE_VALUE);

    wchar_t sub[1024];
    int sub_chars = _snwprintf(sub, 1024, L"\\??\\%ls", target_path);
    REQUIRE(sub_chars > 4 && sub_chars < 1024);
    size_t print_chars = wcslen(target_path);
    REQUIRE(print_chars > 0 && print_chars < 1024);

    size_t sub_bytes = (size_t)sub_chars * sizeof(WCHAR);
    size_t print_bytes = print_chars * sizeof(WCHAR);
    size_t data_len = 8 + sub_bytes + sizeof(WCHAR) + print_bytes + sizeof(WCHAR);
    size_t total_len = 8 + data_len;

    test_mount_point_reparse_t *rb = calloc(1, total_len);
    REQUIRE(rb != NULL);
    rb->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    rb->ReparseDataLength = (WORD)data_len;
    rb->Reserved = 0;
    rb->SubstituteNameOffset = 0;
    rb->SubstituteNameLength = (WORD)sub_bytes;
    rb->PrintNameOffset = (WORD)(sub_bytes + sizeof(WCHAR));
    rb->PrintNameLength = (WORD)print_bytes;
    memcpy(rb->PathBuffer, sub, sub_bytes + sizeof(WCHAR));
    memcpy((uint8_t *)rb->PathBuffer + rb->PrintNameOffset, target_path, print_bytes + sizeof(WCHAR));

    DWORD returned = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, rb, (DWORD)total_len, NULL, 0, &returned, NULL);
    free(rb);
    CloseHandle(h);
    REQUIRE(ok != 0);
}

static void verify_app_container_dacl(const wchar_t *wpath, int expect_dir_inherit) {
    HANDLE h = CreateFileW(wpath, READ_CONTROL | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    REQUIRE(h != INVALID_HANDLE_VALUE);

    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd);
    CloseHandle(h);
    REQUIRE(err == ERROR_SUCCESS);
    REQUIRE(dacl != NULL);

    ACL_SIZE_INFORMATION asi;
    memset(&asi, 0, sizeof asi);
    REQUIRE(GetAclInformation(dacl, &asi, sizeof asi, AclSizeInformation) != 0);

    int seen_app = 0;
    int seen_restricted = 0;
    int seen_system = 0;
    int seen_admins = 0;
    const DWORD want_rx = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    const DWORD want_inherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;

    for (DWORD i = 0; i < asi.AceCount; i++) {
        void *p = NULL;
        REQUIRE(GetAce(dacl, i, &p) != 0 && p != NULL);
        const ACE_HEADER *hd = (const ACE_HEADER *)p;
        if (hd->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            continue;
        }
        const ACCESS_ALLOWED_ACE *ace = (const ACCESS_ALLOWED_ACE *)p;
        PSID sid = (PSID)&((ACCESS_ALLOWED_ACE *)p)->SidStart;
        LPSTR sid_str = NULL;
        REQUIRE(ConvertSidToStringSidA(sid, &sid_str) != 0 && sid_str != NULL);

        if (_stricmp(sid_str, "S-1-15-2-1") == 0) {
            REQUIRE((ace->Mask & want_rx) == want_rx);
            REQUIRE((ace->Mask & ~PION_WIN_OPS_MASK_NON_ADMIN_READ_EXEC) == 0);
            if (expect_dir_inherit) {
                REQUIRE((hd->AceFlags & want_inherit) == want_inherit);
            }
            seen_app = 1;
        } else if (_stricmp(sid_str, "S-1-15-2-2") == 0) {
            REQUIRE((ace->Mask & want_rx) == want_rx);
            REQUIRE((ace->Mask & ~PION_WIN_OPS_MASK_NON_ADMIN_READ_EXEC) == 0);
            if (expect_dir_inherit) {
                REQUIRE((hd->AceFlags & want_inherit) == want_inherit);
            }
            seen_restricted = 1;
        } else if (_stricmp(sid_str, "S-1-5-18") == 0) {
            if ((ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS) {
                seen_system = 1;
            }
        } else if (_stricmp(sid_str, "S-1-5-32-544") == 0) {
            if ((ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS) {
                seen_admins = 1;
            }
        }
        LocalFree(sid_str);
    }

    LocalFree(sd);
    REQUIRE(seen_app);
    REQUIRE(seen_restricted);
    REQUIRE(seen_system);
    REQUIRE(seen_admins);
}

static void verify_no_app_container_dacl(const wchar_t *wpath) {
    HANDLE h = CreateFileW(wpath, READ_CONTROL | FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    REQUIRE(h != INVALID_HANDLE_VALUE);

    PACL dacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd);
    CloseHandle(h);
    REQUIRE(err == ERROR_SUCCESS);
    REQUIRE(dacl != NULL);

    ACL_SIZE_INFORMATION asi;
    memset(&asi, 0, sizeof asi);
    REQUIRE(GetAclInformation(dacl, &asi, sizeof asi, AclSizeInformation) != 0);

    for (DWORD i = 0; i < asi.AceCount; i++) {
        void *p = NULL;
        REQUIRE(GetAce(dacl, i, &p) != 0 && p != NULL);
        const ACE_HEADER *hd = (const ACE_HEADER *)p;
        if (hd->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            continue;
        }
        PSID sid = (PSID)&((ACCESS_ALLOWED_ACE *)p)->SidStart;
        LPSTR sid_str = NULL;
        REQUIRE(ConvertSidToStringSidA(sid, &sid_str) != 0 && sid_str != NULL);
        REQUIRE(_stricmp(sid_str, "S-1-15-2-1") != 0);
        REQUIRE(_stricmp(sid_str, "S-1-15-2-2") != 0);
        LocalFree(sid_str);
    }

    LocalFree(sd);
}

static void remove_tree(const wchar_t *dir) {
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            RemoveDirectoryW(dir);
        } else {
            DeleteFileW(dir);
        }
        return;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        DeleteFileW(dir);
        return;
    }
    wchar_t pattern[1024];
    int n = _snwprintf(pattern, 1024, L"%ls\\*", dir);
    if (n <= 0 || n >= 1024) {
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(pattern, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
                continue;
            }
            wchar_t child[1024];
            int cn = _snwprintf(child, 1024, L"%ls\\%ls", dir, fd.cFileName);
            if (cn > 0 && cn < 1024) {
                remove_tree(child);
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    RemoveDirectoryW(dir);
}

static void cleanup_on_exit(void) {
    if (g_cleanup_root[0] != 0) {
        remove_tree(g_cleanup_root);
    }
}

int main(void) {
    wchar_t temp_dir[MAX_PATH + 1];
    DWORD tlen = GetTempPathW(MAX_PATH + 1, temp_dir);
    REQUIRE(tlen > 0 && tlen <= MAX_PATH);
    while (tlen > 0 && (temp_dir[tlen - 1] == L'\\' || temp_dir[tlen - 1] == L'/')) {
        temp_dir[--tlen] = 0;
    }

    wchar_t root_w[512];
    int rn = _snwprintf(root_w, 512, L"%ls\\pion-win-ops-ac-%lu-%lu", temp_dir,
                        (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount());
    REQUIRE(rn > 0 && rn < 512);
    remove_tree(root_w);
    REQUIRE(CreateDirectoryW(root_w, NULL) != 0);
    wcscpy(g_cleanup_root, root_w);
    atexit(cleanup_on_exit);

    wchar_t staging_w[512], sub_w[512], deep_w[512];
    wchar_t top_file_w[512], sub_file_w[512], deep_file_w[512], inherited_file_w[512];
    wchar_t missing_w[512], outside_w[512], outside_file_w[512], root_link_w[512];
    wchar_t nested_sym_root_w[512], nested_sym_link_w[512];
    wchar_t nested_junc_root_w[512], nested_junc_link_w[512];
    wchar_t null_dacl_w[512];

    REQUIRE(_snwprintf(staging_w, 512, L"%ls\\Application.staging", root_w) > 0);
    REQUIRE(_snwprintf(sub_w, 512, L"%ls\\sub", staging_w) > 0);
    REQUIRE(_snwprintf(deep_w, 512, L"%ls\\deep", sub_w) > 0);
    REQUIRE(_snwprintf(top_file_w, 512, L"%ls\\chrome.dll", staging_w) > 0);
    REQUIRE(_snwprintf(sub_file_w, 512, L"%ls\\icudtl.dat", sub_w) > 0);
    REQUIRE(_snwprintf(deep_file_w, 512, L"%ls\\leaf.pak", deep_w) > 0);
    REQUIRE(_snwprintf(inherited_file_w, 512, L"%ls\\after_grant.dll", sub_w) > 0);
    REQUIRE(_snwprintf(missing_w, 512, L"%ls\\does-not-exist", root_w) > 0);
    REQUIRE(_snwprintf(outside_w, 512, L"%ls\\outside-unprotected", root_w) > 0);
    REQUIRE(_snwprintf(outside_file_w, 512, L"%ls\\target.txt", outside_w) > 0);
    REQUIRE(_snwprintf(root_link_w, 512, L"%ls\\root-link", root_w) > 0);
    REQUIRE(_snwprintf(nested_sym_root_w, 512, L"%ls\\nested-sym-root", root_w) > 0);
    REQUIRE(_snwprintf(nested_sym_link_w, 512, L"%ls\\escape-sym", nested_sym_root_w) > 0);
    REQUIRE(_snwprintf(nested_junc_root_w, 512, L"%ls\\nested-junc-root", root_w) > 0);
    REQUIRE(_snwprintf(nested_junc_link_w, 512, L"%ls\\escape-junc", nested_junc_root_w) > 0);
    REQUIRE(_snwprintf(null_dacl_w, 512, L"%ls\\null-dacl-dir", root_w) > 0);

    char staging_u8[1024], sub_u8[1024], deep_u8[1024];
    char top_file_u8[1024], sub_file_u8[1024], deep_file_u8[1024], inherited_file_u8[1024];
    char missing_u8[1024], root_link_u8[1024];
    char nested_sym_root_u8[1024], nested_junc_root_u8[1024], null_dacl_u8[1024];

    int staging_len = utf16_to_utf8_buf(staging_w, staging_u8, sizeof staging_u8);
    int sub_len = utf16_to_utf8_buf(sub_w, sub_u8, sizeof sub_u8);
    int deep_len = utf16_to_utf8_buf(deep_w, deep_u8, sizeof deep_u8);
    int top_file_len = utf16_to_utf8_buf(top_file_w, top_file_u8, sizeof top_file_u8);
    int sub_file_len = utf16_to_utf8_buf(sub_file_w, sub_file_u8, sizeof sub_file_u8);
    int deep_file_len = utf16_to_utf8_buf(deep_file_w, deep_file_u8, sizeof deep_file_u8);
    int inherited_file_len = utf16_to_utf8_buf(inherited_file_w, inherited_file_u8, sizeof inherited_file_u8);
    int missing_len = utf16_to_utf8_buf(missing_w, missing_u8, sizeof missing_u8);
    int root_link_len = utf16_to_utf8_buf(root_link_w, root_link_u8, sizeof root_link_u8);
    int nested_sym_root_len = utf16_to_utf8_buf(nested_sym_root_w, nested_sym_root_u8, sizeof nested_sym_root_u8);
    int nested_junc_root_len = utf16_to_utf8_buf(nested_junc_root_w, nested_junc_root_u8, sizeof nested_junc_root_u8);
    int null_dacl_len = utf16_to_utf8_buf(null_dacl_w, null_dacl_u8, sizeof null_dacl_u8);
    REQUIRE(staging_len > 0 && sub_len > 0 && deep_len > 0 && top_file_len > 0 && sub_file_len > 0 &&
            deep_file_len > 0 && inherited_file_len > 0 && missing_len > 0 && root_link_len > 0 &&
            nested_sym_root_len > 0 && nested_junc_root_len > 0 && null_dacl_len > 0);

    int64_t out[2] = {0, 0};

    // 1. Create admin-only staging directory with nested subdirectories and files.
    REQUIRE_ST(pion_win_ops_ensure_admin_only_dir((const uint8_t *)staging_u8, staging_len, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)staging_u8, staging_len, 1,
                                                 PION_WIN_OPS_POLICY_ADMIN_ONLY, out),
               PION_WIN_OPS_OK, out);
    create_admin_owned_dir(sub_w);
    create_admin_owned_dir(deep_w);
    create_admin_owned_file(top_file_w);
    create_admin_owned_file(sub_file_w);
    create_admin_owned_file(deep_file_w);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)sub_u8, sub_len, 1,
                                                 PION_WIN_OPS_POLICY_ADMIN_ONLY, out),
               PION_WIN_OPS_OK, out);

    // 2. Grant AppContainer read+exec recursively via native advapi32.dll API.
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)staging_u8, staging_len, out),
               PION_WIN_OPS_OK, out);

    // 3. Verify NonAdminReadExec passes on every directory and file, while AdminOnly now fails.
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)staging_u8, staging_len, 1,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)sub_u8, sub_len, 1,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)deep_u8, deep_len, 1,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)top_file_u8, top_file_len, 0,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)sub_file_u8, sub_file_len, 0,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)deep_file_u8, deep_file_len, 0,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)staging_u8, staging_len, 1,
                                                 PION_WIN_OPS_POLICY_ADMIN_ONLY, out),
               PION_WIN_OPS_E_UNSAFE_ACL, out);

    // 4. Inspect DACLs directly: S-1-15-2-1 and S-1-15-2-2 have (OI)(CI)(RX) on dirs and (RX) on files,
    //    while SYSTEM and Administrators full control remain intact.
    verify_app_container_dacl(staging_w, 1);
    verify_app_container_dacl(sub_w, 1);
    verify_app_container_dacl(deep_w, 1);
    verify_app_container_dacl(top_file_w, 0);
    verify_app_container_dacl(sub_file_w, 0);
    verify_app_container_dacl(deep_file_w, 0);

    // 5. Idempotency: calling a second time succeeds and keeps the exact same invariants.
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)staging_u8, staging_len, out),
               PION_WIN_OPS_OK, out);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)staging_u8, staging_len, 1,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    verify_app_container_dacl(staging_w, 1);

    // 6. Newly created child inherits AppContainer (RX) via (OI)(CI).
    create_admin_owned_file(inherited_file_w);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)inherited_file_u8, inherited_file_len, 0,
                                                 PION_WIN_OPS_POLICY_NON_ADMIN_READ_EXEC, out),
               PION_WIN_OPS_OK, out);
    verify_app_container_dacl(inherited_file_w, 0);

    // 7. Missing path returns NOT_FOUND.
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)missing_u8, missing_len, out),
               PION_WIN_OPS_E_NOT_FOUND, out);

    // 8. Root reparse point targeting an unprotected directory with a child file is refused with
    //    REPARSE_POINT and neither target nor its child receives AppContainer ACEs.
    REQUIRE(CreateDirectoryW(outside_w, NULL) != 0);
    create_plain_file(outside_file_w);
    verify_no_app_container_dacl(outside_w);
    verify_no_app_container_dacl(outside_file_w);
    create_dir_symlink(root_link_w, outside_w);
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)root_link_u8, root_link_len, out),
               PION_WIN_OPS_E_REPARSE_POINT, out);
    REQUIRE(out[0] == PION_WIN_OPS_REPARSE_LINK);
    verify_no_app_container_dacl(outside_w);
    verify_no_app_container_dacl(outside_file_w);

    // 9a. Nested directory symlink is rejected during pre-scan before any DACL is written (root,
    //     unprotected target, and target's child file all remain untouched).
    REQUIRE_ST(pion_win_ops_ensure_admin_only_dir((const uint8_t *)nested_sym_root_u8, nested_sym_root_len, out),
               PION_WIN_OPS_OK, out);
    create_dir_symlink(nested_sym_link_w, outside_w);
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)nested_sym_root_u8,
                                                          nested_sym_root_len, out),
               PION_WIN_OPS_E_REPARSE_POINT, out);
    REQUIRE(out[0] == PION_WIN_OPS_REPARSE_LINK);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)nested_sym_root_u8, nested_sym_root_len, 1,
                                                 PION_WIN_OPS_POLICY_ADMIN_ONLY, out),
               PION_WIN_OPS_OK, out);
    verify_no_app_container_dacl(nested_sym_root_w);
    verify_no_app_container_dacl(outside_w);
    verify_no_app_container_dacl(outside_file_w);

    // 9b. Nested NTFS directory junction (IO_REPARSE_TAG_MOUNT_POINT) is likewise rejected during
    //     pre-scan before any DACL is written.
    REQUIRE_ST(pion_win_ops_ensure_admin_only_dir((const uint8_t *)nested_junc_root_u8, nested_junc_root_len, out),
               PION_WIN_OPS_OK, out);
    create_dir_junction(nested_junc_link_w, outside_w);
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)nested_junc_root_u8,
                                                          nested_junc_root_len, out),
               PION_WIN_OPS_E_REPARSE_POINT, out);
    REQUIRE(out[0] == PION_WIN_OPS_REPARSE_LINK);
    REQUIRE_ST(pion_win_ops_verify_path_security((const uint8_t *)nested_junc_root_u8, nested_junc_root_len, 1,
                                                 PION_WIN_OPS_POLICY_ADMIN_ONLY, out),
               PION_WIN_OPS_OK, out);
    verify_no_app_container_dacl(nested_junc_root_w);
    verify_no_app_container_dacl(outside_w);
    verify_no_app_container_dacl(outside_file_w);

    // 10. NULL DACL is refused with UNSAFE_ACL (ACL_NO_DACL) instead of being rewritten.
    REQUIRE(CreateDirectoryW(null_dacl_w, NULL) != 0);
    REQUIRE(SetNamedSecurityInfoW(null_dacl_w, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, NULL, NULL) ==
            ERROR_SUCCESS);
    REQUIRE_ST(pion_win_ops_grant_app_container_read_exec((const uint8_t *)null_dacl_u8, null_dacl_len, out),
               PION_WIN_OPS_E_UNSAFE_ACL, out);
    REQUIRE(out[0] == PION_WIN_OPS_ACL_NO_DACL);

    printf("pion_win_ops_win_test: all checks passed\n");
    return 0;
}
