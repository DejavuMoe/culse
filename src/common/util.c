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

size_t culse_utf8_seq_len(const char *s, size_t avail) {
    if (s == NULL || avail == 0U) return 0U;
    const unsigned char *p = (const unsigned char *)s;
    unsigned char c = p[0];
    if (c < 0x80U) return 1U;
    size_t n;
    /* Second-byte bounds exclude overlong forms, UTF-16 surrogates and anything above U+10FFFF */
    unsigned char lo = 0x80U, hi = 0xBFU;
    if (c >= 0xC2U && c <= 0xDFU) {
        n = 2U;
    } else if (c == 0xE0U) {
        n = 3U; lo = 0xA0U;
    } else if ((c >= 0xE1U && c <= 0xECU) || c == 0xEEU || c == 0xEFU) {
        n = 3U;
    } else if (c == 0xEDU) {
        n = 3U; hi = 0x9FU;
    } else if (c == 0xF0U) {
        n = 4U; lo = 0x90U;
    } else if (c >= 0xF1U && c <= 0xF3U) {
        n = 4U;
    } else if (c == 0xF4U) {
        n = 4U; hi = 0x8FU;
    } else {
        return 0U;
    }
    if (avail < n || p[1] < lo || p[1] > hi) return 0U;
    for (size_t i = 2U; i < n; i++) {
        if ((p[i] & 0xC0U) != 0x80U) return 0U;
    }
    return n;
}

bool culse_utf8_valid(const char *s, size_t len) {
    if (s == NULL) return len == 0U;
    size_t i = 0;
    while (i < len) {
        size_t n = culse_utf8_seq_len(s + i, len - i);
        if (n == 0U) return false;
        i += n;
    }
    return true;
}

void culse_strlcpy(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t n = strnlen(src, cap - 1U);
    /* A cut never splits a UTF-8 character: back off to the start of the one that did not fit */
    if (src[n] != '\0') {
        while (n > 0U && ((unsigned char)src[n] & 0xC0U) == 0x80U) n--;
    }
    if (n > 0U) memcpy(dst, src, n);
    dst[n] = '\0';
}

void culse_strlcpy_clean(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t i = 0, j = 0;
    while (src[i] != '\0') {
        unsigned char ch = (unsigned char)src[i];
        if (ch < 0x20U || ch == 0x7fU) { i++; continue; }
        /* The sequence check stops at the terminator: NUL is never a continuation byte */
        size_t n = culse_utf8_seq_len(src + i, 4U);
        if (n == 0U) { i++; continue; }
        if (j + n + 1U > cap) break;
        memcpy(dst + j, src + i, n);
        j += n;
        i += n;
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
    if (used >= total) return 100U;
    /* Halve both until used * 100 + total / 2 cannot overflow (agents report raw 64-bit counters) */
    while (used > UINT64_MAX / 200ULL) {
        used >>= 1U;
        total >>= 1U;
    }
    uint64_t p = (used * 100ULL + (total / 2ULL)) / total;
    return (uint8_t)(p > 100ULL ? 100ULL : p);
}
