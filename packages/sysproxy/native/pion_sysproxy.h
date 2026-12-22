#ifndef PION_SYSPROXY_H
#define PION_SYSPROXY_H

#include <stdint.h>

// Positive: owned snapshot byte length. Zero: unconfigured. Negative: unsupported or read error.
enum {
    PION_SYSPROXY_UNSUPPORTED = -1,
    PION_SYSPROXY_READ_ERROR = -2
};

// UTF-8 records: u8 tag, u32 little-endian length, value bytes. Only BYPASS may repeat.
enum {
    PION_SYSPROXY_HTTP = 1,
    PION_SYSPROXY_HTTPS,
    PION_SYSPROXY_SOCKS,
    PION_SYSPROXY_BYPASS,
    PION_SYSPROXY_PAC,
    PION_SYSPROXY_DEFAULT_PROXY,
    PION_SYSPROXY_PROXY_SPEC,
    PION_SYSPROXY_AUTO_DETECT,
    PION_SYSPROXY_EXCLUDE_SIMPLE,
    PION_SYSPROXY_REVERSE_BYPASS,
    PION_SYSPROXY_ENV_NAMES,
    PION_SYSPROXY_USE_HTTP_FOR_ALL,
    PION_SYSPROXY_FTP
};

// On success *out is owned by the caller. On a read error it is NULL and *os_error may be set.
int64_t pion_sysproxy_read(void **out, int64_t *os_error);
void pion_sysproxy_free(void *out);

#endif
