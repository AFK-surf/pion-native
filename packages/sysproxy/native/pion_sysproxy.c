#if defined(__linux__) && !defined(__ANDROID__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "pion_sysproxy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#if defined(_WIN32) || (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))
#define PION_SYSPROXY_DESKTOP 1

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    int failed;
    int configured;
    int64_t os_error;
} snapshot;

static void field(snapshot *s, uint8_t tag, const char *value, size_t len) {
    if (s->failed) {
        return;
    }
    if (s->len > (size_t)INT32_MAX - 5 || len > (size_t)INT32_MAX - 5 - s->len) {
        s->failed = 1;
        return;
    }
    size_t need = s->len + 5 + len;
    if (need > s->cap) {
        size_t cap = s->cap == 0 ? 256 : s->cap * 2;
        if (cap < need || cap > INT32_MAX) {
            cap = need;
        }
        uint8_t *p = realloc(s->data, cap);
        if (p == NULL) {
            s->failed = 1;
            return;
        }
        s->data = p;
        s->cap = cap;
    }
    s->data[s->len++] = tag;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        s->data[s->len++] = (uint8_t)(len >> shift);
    }
    if (len != 0) {
        memcpy(s->data + s->len, value, len);
        s->len += len;
    }
}

static void text_field(snapshot *s, uint8_t tag, const char *value) {
    if (value != NULL && value[0] != '\0') {
        field(s, tag, value, strlen(value));
    }
}
#endif

#if (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))
// Assemble host and port only when the source stores them separately. Supply no default port.
static void endpoint(snapshot *s, uint8_t tag, const char *host, int port) {
    if (host == NULL || host[0] == '\0') {
        return;
    }
    if (port <= 0) {
        text_field(s, tag, host);
        return;
    }
    int bracket = strchr(host, ':') != NULL && host[0] != '[';
    size_t cap = strlen(host) + 16;
    char *value = malloc(cap);
    if (value == NULL) {
        s->failed = 1;
        return;
    }
    snprintf(value, cap, bracket ? "[%s]:%d" : "%s:%d", host, port);
    text_field(s, tag, value);
    free(value);
}
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#endif

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
static void bypass_list(snapshot *s, const char *list, const char *separators) {
    while (*list) {
        list += strspn(list, separators);
        size_t len = strcspn(list, separators);
        if (len != 0) {
            field(s, PION_SYSPROXY_BYPASS, list, len);
        }
        list += len;
    }
}
#endif

#ifdef _WIN32
static char *utf8(snapshot *s, const wchar_t *wide) {
    if (wide == NULL) {
        return NULL;
    }
    int len = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, NULL, 0, NULL, NULL);
    char *value = len > 0 ? malloc((size_t)len) : NULL;
    if (value == NULL) {
        s->failed = 1;
        if (len == 0) {
            s->os_error = GetLastError();
        }
    } else if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, value, len, NULL, NULL) != len) {
        s->failed = 1;
        s->os_error = GetLastError();
        free(value);
        return NULL;
    }
    return value;
}

static void windows_proxy(snapshot *s, const char *spec) {
    text_field(s, PION_SYSPROXY_PROXY_SPEC, spec);
    // WinINet accepts a default entry plus protocol-specific entries separated by whitespace or ';'.
    static const struct { const char *prefix; uint8_t tag; } protocols[] = {
        {"http=", PION_SYSPROXY_HTTP}, {"https=", PION_SYSPROXY_HTTPS},
        {"socks=", PION_SYSPROXY_SOCKS}, {"ftp=", PION_SYSPROXY_FTP},
    };
    unsigned seen = 0;
    while (*spec) {
        spec += strspn(spec, "; \t\r\n");
        size_t len = strcspn(spec, "; \t\r\n");
        uint8_t tag = 0;
        size_t prefix = 0;
        if (len != 0 && memchr(spec, '=', len) == NULL) {
            tag = PION_SYSPROXY_DEFAULT_PROXY;
        }
        for (size_t i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
            size_t n = strlen(protocols[i].prefix);
            if (len > n && _strnicmp(spec, protocols[i].prefix, n) == 0) {
                tag = protocols[i].tag;
                prefix = n;
                break;
            }
        }
        if (tag != 0 && (seen & (1u << tag)) == 0) {
            field(s, tag, spec + prefix, len - prefix);
            seen |= 1u << tag;
        }
        spec += len;
    }
}

static void platform_read(snapshot *s) {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg = {0};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) {
            s->os_error = error;
            s->failed = 1;
        }
    } else {
        char *spec = utf8(s, cfg.lpszProxy);
        char *pac = utf8(s, cfg.lpszAutoConfigUrl);
        char *bypass = utf8(s, cfg.lpszProxyBypass);
        s->configured = cfg.fAutoDetect || (spec != NULL && *spec) || (pac != NULL && *pac);
        if (spec != NULL) {
            windows_proxy(s, spec);
        }
        if (bypass != NULL) {
            bypass_list(s, bypass, ";, \t\r\n");
        }
        text_field(s, PION_SYSPROXY_PAC, pac);
        if (cfg.fAutoDetect) {
            field(s, PION_SYSPROXY_AUTO_DETECT, NULL, 0);
        }
        free(bypass);
        free(pac);
        free(spec);
    }
    GlobalFree(cfg.lpszProxyBypass);
    GlobalFree(cfg.lpszAutoConfigUrl);
    GlobalFree(cfg.lpszProxy);
}

#elif defined(__APPLE__) && TARGET_OS_OSX
#include <CFNetwork/CFNetwork.h>
#include <CoreFoundation/CoreFoundation.h>

static int cf_int(CFDictionaryRef d, CFStringRef key) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    int n = 0;
    if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(v, kCFNumberIntType, &n);
    }
    return n;
}

static char *cf_text(snapshot *s, CFTypeRef v) {
    if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
        return NULL;
    }
    CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(v), kCFStringEncodingUTF8);
    char *p = max >= 0 && max < INT32_MAX ? malloc((size_t)max + 1) : NULL;
    if (p == NULL || !CFStringGetCString(v, p, max + 1, kCFStringEncodingUTF8)) {
        free(p);
        s->failed = 1;
        return NULL;
    }
    return p;
}

static void platform_read(snapshot *s) {
    CFDictionaryRef d = CFNetworkCopySystemProxySettings();
    if (d == NULL) {
        s->failed = 1;
        return;
    }
    const struct {
        CFStringRef enable, host, port;
        uint8_t tag;
    } protocols[] = {
        {kCFNetworkProxiesHTTPEnable, kCFNetworkProxiesHTTPProxy, kCFNetworkProxiesHTTPPort, PION_SYSPROXY_HTTP},
        {kCFNetworkProxiesHTTPSEnable, kCFNetworkProxiesHTTPSProxy, kCFNetworkProxiesHTTPSPort, PION_SYSPROXY_HTTPS},
        {kCFNetworkProxiesSOCKSEnable, kCFNetworkProxiesSOCKSProxy, kCFNetworkProxiesSOCKSPort, PION_SYSPROXY_SOCKS},
        {kCFNetworkProxiesFTPEnable, kCFNetworkProxiesFTPProxy, kCFNetworkProxiesFTPPort, PION_SYSPROXY_FTP},
    };
    for (size_t i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
        if (cf_int(d, protocols[i].enable)) {
            char *host = cf_text(s, CFDictionaryGetValue(d, protocols[i].host));
            endpoint(s, protocols[i].tag, host, cf_int(d, protocols[i].port));
            s->configured |= host != NULL && *host;
            free(host);
        }
    }
    if (cf_int(d, kCFNetworkProxiesProxyAutoConfigEnable)) {
        char *pac = cf_text(s, CFDictionaryGetValue(d, kCFNetworkProxiesProxyAutoConfigURLString));
        text_field(s, PION_SYSPROXY_PAC, pac);
        s->configured |= pac != NULL && *pac;
        free(pac);
    }
    if (cf_int(d, kCFNetworkProxiesProxyAutoDiscoveryEnable)) {
        s->configured = 1;
        field(s, PION_SYSPROXY_AUTO_DETECT, NULL, 0);
    }
    if (cf_int(d, kCFNetworkProxiesExcludeSimpleHostnames)) {
        field(s, PION_SYSPROXY_EXCLUDE_SIMPLE, NULL, 0);
    }
    CFTypeRef list = CFDictionaryGetValue(d, kCFNetworkProxiesExceptionsList);
    if (list != NULL && CFGetTypeID(list) == CFArrayGetTypeID()) {
        CFIndex count = CFArrayGetCount(list);
        for (CFIndex i = 0; i < count; i++) {
            char *item = cf_text(s, CFArrayGetValueAtIndex(list, i));
            text_field(s, PION_SYSPROXY_BYPASS, item);
            free(item);
        }
    }
    CFRelease(d);
}

#elif defined(__linux__) && !defined(__ANDROID__)
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    void *(*schema_source)(void);
    void *(*schema_lookup)(void *, const char *, int);
    void (*schema_unref)(void *);
    int (*has_key)(void *, const char *);
    void *(*settings_new)(void *, void *, const char *);
    char *(*get_string)(void *, const char *);
    char **(*get_strv)(void *, const char *);
    int (*get_int)(void *, const char *);
    int (*get_boolean)(void *, const char *);
    void (*unref)(void *);
    void (*free_value)(void *);
    void (*free_strv)(char **);
} gio_api;

static int gio_load(void *lib, gio_api *api) {
#define LOAD(member, symbol) do { \
    void *fn = dlsym(lib, symbol); \
    if (fn == NULL) return 0; \
    _Static_assert(sizeof(api->member) == sizeof(fn), "POSIX function pointer size"); \
    memcpy(&api->member, &fn, sizeof(fn)); \
} while (0)
    LOAD(schema_source, "g_settings_schema_source_get_default");
    LOAD(schema_lookup, "g_settings_schema_source_lookup");
    LOAD(schema_unref, "g_settings_schema_unref");
    LOAD(has_key, "g_settings_schema_has_key");
    LOAD(settings_new, "g_settings_new_full");
    LOAD(get_string, "g_settings_get_string");
    LOAD(get_strv, "g_settings_get_strv");
    LOAD(get_int, "g_settings_get_int");
    LOAD(get_boolean, "g_settings_get_boolean");
    LOAD(unref, "g_object_unref");
    LOAD(free_value, "g_free");
    LOAD(free_strv, "g_strfreev");
#undef LOAD
    return 1;
}

static void gnome_manual(snapshot *s, const gio_api *a, void *source) {
    static const struct { const char *schema; uint8_t tag; } protocols[] = {
        {"org.gnome.system.proxy.http", PION_SYSPROXY_HTTP},
        {"org.gnome.system.proxy.https", PION_SYSPROXY_HTTPS},
        {"org.gnome.system.proxy.socks", PION_SYSPROXY_SOCKS},
        {"org.gnome.system.proxy.ftp", PION_SYSPROXY_FTP},
    };
    for (size_t i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
        void *schema = a->schema_lookup(source, protocols[i].schema, 1);
        if (schema == NULL || !a->has_key(schema, "host") || !a->has_key(schema, "port")) {
            if (schema != NULL) {
                a->schema_unref(schema);
            }
            s->failed = 1;
            return;
        }
        void *settings = a->settings_new(schema, NULL, NULL);
        char *host = a->get_string(settings, "host");
        endpoint(s, protocols[i].tag, host, a->get_int(settings, "port"));
        s->configured |= host != NULL && *host;
        a->free_value(host);
        a->unref(settings);
        a->schema_unref(schema);
    }
}

static void gnome_settings(snapshot *s, const gio_api *a, void *source, void *schema) {
    if (!a->has_key(schema, "mode") || !a->has_key(schema, "autoconfig-url") ||
        !a->has_key(schema, "ignore-hosts")) {
        s->failed = 1;
        return;
    }
    void *settings = a->settings_new(schema, NULL, NULL);
    char *mode = a->get_string(settings, "mode");
    if (mode == NULL) {
        s->failed = 1;
    } else if (strcmp(mode, "manual") == 0) {
        gnome_manual(s, a, source);
        if (a->has_key(schema, "use-same-proxy") && a->get_boolean(settings, "use-same-proxy")) {
            field(s, PION_SYSPROXY_USE_HTTP_FOR_ALL, NULL, 0);
        }
    } else if (strcmp(mode, "auto") == 0) {
        char *pac = a->get_string(settings, "autoconfig-url");
        text_field(s, PION_SYSPROXY_PAC, pac);
        // Empty URL in automatic mode requests discovery.
        if (pac == NULL || *pac == '\0') {
            field(s, PION_SYSPROXY_AUTO_DETECT, NULL, 0);
        }
        s->configured = 1;
        a->free_value(pac);
    } else if (strcmp(mode, "none") != 0) {
        s->failed = 1;
    }
    if (s->configured) {
        char **list = a->get_strv(settings, "ignore-hosts");
        for (size_t i = 0; list != NULL && list[i] != NULL; i++) {
            text_field(s, PION_SYSPROXY_BYPASS, list[i]);
        }
        a->free_strv(list);
    }
    a->free_value(mode);
    a->unref(settings);
}

// Keep GLib/GIO code mapped after dlclose: it can register process-wide types and modules.
static int read_gnome(snapshot *s) {
    void *lib = dlopen("libgio-2.0.so.0", RTLD_LOCAL | RTLD_LAZY | RTLD_NODELETE);
    if (lib == NULL) {
        return 0;
    }
    int found = 0;
    gio_api a;
    if (gio_load(lib, &a)) {
        void *source = a.schema_source();
        void *schema = source == NULL ? NULL : a.schema_lookup(source, "org.gnome.system.proxy", 1);
        if (schema != NULL) {
            gnome_settings(s, &a, source, schema);
            a.schema_unref(schema);
            found = 1;
        }
    } else {
        s->failed = 1;
        found = 1;
    }
    dlclose(lib);
    return found;
}

static char *trim(char *p) {
    while (isspace((unsigned char)*p)) {
        p++;
    }
    char *end = p + strlen(p);
    while (end != p && isspace((unsigned char)end[-1])) {
        *--end = '\0';
    }
    return p;
}

static void kde_settings(snapshot *s, FILE *file) {
    static const char *keys[] = {
        "ProxyType", "httpProxy", "httpsProxy", "socksProxy", "ftpProxy",
        "NoProxyFor", "Proxy Config Script", "ReversedException",
    };
    char *values[sizeof(keys) / sizeof(keys[0])] = {0};
    int in_proxy = 0;
    const size_t limit = 1024 * 1024;
    char *data = malloc(limit + 1);
    if (data == NULL) {
        s->failed = 1;
        return;
    }
    size_t n = fread(data, 1, limit + 1, file);
    if (n > limit || ferror(file) || memchr(data, 0, n) != NULL) {
        s->failed = 1;
        free(data);
        return;
    }
    data[n] = '\0';
    char *next = data;
    while (next != NULL) {
        char *line = next;
        next = strchr(line, '\n');
        if (next != NULL) {
            *next++ = '\0';
        }
        char *key = trim(line);
        if (*key == '[') {
            in_proxy = strcmp(key, "[Proxy Settings]") == 0;
        } else if (in_proxy && *key != '#' && *key != ';') {
            char *value = strchr(key, '=');
            if (value == NULL) {
                continue;
            }
            *value++ = '\0';
            for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
                if (strcmp(trim(key), keys[i]) == 0) {
                    free(values[i]);
                    values[i] = strdup(trim(value));
                    if (values[i] == NULL) {
                        s->failed = 1;
                    }
                    break;
                }
            }
        }
    }
    free(data);

    const char *mode = values[0] == NULL ? "0" : values[0];
    if (strcmp(mode, "1") == 0 || strcmp(mode, "4") == 0) {
        text_field(s, PION_SYSPROXY_HTTP, values[1]);
        text_field(s, PION_SYSPROXY_HTTPS, values[2]);
        text_field(s, PION_SYSPROXY_SOCKS, values[3]);
        text_field(s, PION_SYSPROXY_FTP, values[4]);
        if (strcmp(mode, "4") == 0) {
            field(s, PION_SYSPROXY_ENV_NAMES, NULL, 0);
            text_field(s, PION_SYSPROXY_BYPASS, values[5]);
        } else if (values[5] != NULL) {
            bypass_list(s, values[5], ", \t");
        }
        for (size_t i = 1; i <= 4; i++) {
            s->configured |= values[i] != NULL && *values[i];
        }
        if (values[7] != NULL && (strcmp(values[7], "true") == 0 || strcmp(values[7], "1") == 0)) {
            field(s, PION_SYSPROXY_REVERSE_BYPASS, NULL, 0);
        }
    } else if (strcmp(mode, "2") == 0) {
        text_field(s, PION_SYSPROXY_PAC, values[6]);
        s->configured = values[6] != NULL && *values[6];
    } else if (strcmp(mode, "3") == 0) {
        field(s, PION_SYSPROXY_AUTO_DETECT, NULL, 0);
        s->configured = 1;
    } else if (strcmp(mode, "0") != 0) {
        s->failed = 1;
    }
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        free(values[i]);
    }
}

static void read_kde(snapshot *s) {
    const char *base = getenv("XDG_CONFIG_HOME");
    const char *suffix = "/kioslaverc";
    if (base == NULL || base[0] != '/') {
        base = getenv("HOME");
        suffix = "/.config/kioslaverc";
    }
    if (base == NULL || base[0] != '/') {
        return;
    }
    size_t cap = strlen(base) + strlen(suffix) + 1;
    char *path = malloc(cap);
    if (path == NULL) {
        s->failed = 1;
        return;
    }
    snprintf(path, cap, "%s%s", base, suffix);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    int error = errno;
    free(path);
    if (fd < 0) {
        if (error != ENOENT) {
            s->failed = 1;
            s->os_error = error;
        }
        return;
    }
    struct stat st;
    FILE *file = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 1024 * 1024) {
        file = fdopen(fd, "r");
    }
    if (file == NULL) {
        s->failed = 1;
        close(fd);
        return;
    }
    kde_settings(s, file);
    fclose(file);
}

static void platform_read(snapshot *s) {
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    for (const char *p = desktop; p != NULL && *p != '\0';) {
        size_t len = strcspn(p, ":");
        if (len == 3 && strncasecmp(p, "KDE", len) == 0) {
            read_kde(s);
            return;
        }
        p += len;
        if (*p == ':') {
            p++;
        }
    }
    if (!read_gnome(s)) {
        read_kde(s);
    }
}
#endif

int64_t pion_sysproxy_read(void **out, int64_t *os_error) {
    if (out == NULL || os_error == NULL) {
        return PION_SYSPROXY_READ_ERROR;
    }
    *out = NULL;
    *os_error = 0;
#ifdef PION_SYSPROXY_DESKTOP
    snapshot s = {0};
    platform_read(&s);
    if (!s.failed && s.configured && s.len != 0) {
        *out = s.data;
        return (int64_t)s.len;
    }
    free(s.data);
    *os_error = s.os_error;
    return s.failed ? PION_SYSPROXY_READ_ERROR : 0;
#else
    return PION_SYSPROXY_UNSUPPORTED;
#endif
}

void pion_sysproxy_free(void *out) {
    free(out);
}
