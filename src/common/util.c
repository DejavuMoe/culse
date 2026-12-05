#include "culse/common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

int64_t culse_now_utc_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec;
}

uint64_t culse_now_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

culse_err_t culse_random_bytes(uint8_t *dst, size_t len) {
    if (dst == NULL && len > 0) {
        return CULSE_ERR_INVAL;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = getrandom(dst + off, len - off, 0);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return CULSE_ERR_IO;
    }
    return CULSE_OK;
}

culse_err_t culse_hex_encode(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap) {
    static const char lut[] = "0123456789abcdef";
    if ((src == NULL && src_len > 0) || dst == NULL) {
        return CULSE_ERR_INVAL;
    }
    if (src_len > (SIZE_MAX - 1U) / 2U || dst_cap < src_len * 2U + 1U) {
        return CULSE_ERR_LIMIT;
    }
    for (size_t i = 0; i < src_len; i++) {
        dst[i * 2U]      = lut[(src[i] >> 4U) & 0x0FU];
        dst[i * 2U + 1U] = lut[src[i] & 0x0FU];
    }
    dst[src_len * 2U] = '\0';
    return CULSE_OK;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

culse_err_t culse_hex_decode(const char *hex, size_t hex_len, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (hex == NULL || dst == NULL || (hex_len % 2U) != 0U) {
        return CULSE_ERR_INVAL;
    }
    size_t need = hex_len / 2U;
    if (need > dst_cap) {
        return CULSE_ERR_LIMIT;
    }
    for (size_t i = 0; i < need; i++) {
        int hi = hex_nibble(hex[i * 2U]);
        int lo = hex_nibble(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return CULSE_ERR_INVAL;
        }
        dst[i] = (uint8_t)((hi << 4) | lo);
    }
    if (out_len != NULL) {
        *out_len = need;
    }
    return CULSE_OK;
}

void culse_wipe(void *ptr, size_t len) {
    if (ptr == NULL || len == 0U) return;
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len-- > 0U) {
        *p++ = 0U;
    }
}

void culse_strlcpy(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t n = strnlen(src, cap - 1U);
    if (n > 0U) memcpy(dst, src, n);
    dst[n] = '\0';
}

void culse_strlcpy_clean(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1U < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 0x20U || ch == 0x7fU) continue;
        dst[j++] = (char)ch;
    }
    dst[j] = '\0';
}

char *culse_trim_inplace(char *s) {
    if (s == NULL) return NULL;
    while (*s != '\0' && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0U && isspace((unsigned char)s[len - 1U])) {
        s[--len] = '\0';
    }
    return s;
}

uint8_t culse_pct_u64(uint64_t used, uint64_t total) {
    if (total == 0ULL) return 0U;
    uint64_t p = (used * 100ULL + (total / 2ULL)) / total;
    return (uint8_t)(p > 100ULL ? 100ULL : p);
}
