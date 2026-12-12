#ifndef CULSE_COMMON_H
#define CULSE_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CULSE_OK = 0,
    CULSE_ERR_INVAL = -1,
    CULSE_ERR_NOMEM = -2,
    CULSE_ERR_IO = -3,
    CULSE_ERR_LIMIT = -4,
    CULSE_ERR_AUTH = -5,
    CULSE_ERR_PROTO = -6,
    CULSE_ERR_UNSUPPORTED = -7
} culse_err_t;

typedef enum {
    CULSE_LOG_ERROR = 0,
    CULSE_LOG_WARN  = 1,
    CULSE_LOG_INFO  = 2
} culse_log_level_t;

/* Logging */
void culse_log_msg(culse_log_level_t level, const char *component, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define CULSE_LOGE(comp, ...) culse_log_msg(CULSE_LOG_ERROR, (comp), __VA_ARGS__)
#define CULSE_LOGW(comp, ...) culse_log_msg(CULSE_LOG_WARN,  (comp), __VA_ARGS__)
#define CULSE_LOGI(comp, ...) culse_log_msg(CULSE_LOG_INFO,  (comp), __VA_ARGS__)

/* Clocks (UTC unix seconds / monotonic milliseconds) */
int64_t culse_now_utc_sec(void);
uint64_t culse_now_mono_ms(void);

/* CSPRNG, secure wipe & hex helpers */
culse_err_t culse_random_bytes(uint8_t *dst, size_t len);
void culse_wipe(void *ptr, size_t len);
culse_err_t culse_hex_encode(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap);
culse_err_t culse_hex_decode(const char *hex, size_t hex_len, uint8_t *dst, size_t dst_cap, size_t *out_len);

/* UTF-8 */
/*
 * Length (1-4) of the well-formed UTF-8 character at s, reading at most `avail` bytes, or 0 when the
 * bytes there are not one (stray continuation byte, overlong form, surrogate, above U+10FFFF, cut short).
 */
size_t culse_utf8_seq_len(const char *s, size_t avail);
/* True when s[0..len) is well-formed UTF-8. */
bool culse_utf8_valid(const char *s, size_t len);

/* Shared bounded string & numeric helpers */
/* Bounded copy; a cut falls on a UTF-8 character boundary. */
void culse_strlcpy(char *dst, size_t cap, const char *src);
/*
 * Copies src into dst while stripping CR, LF and ASCII control chars (< 0x20, 0x7f) and bytes that
 * are not well-formed UTF-8. Stops before a character that does not fit, so dst is always valid UTF-8.
 */
void culse_strlcpy_clean(char *dst, size_t cap, const char *src);
char *culse_trim_inplace(char *s);
uint8_t culse_pct_u64(uint64_t used, uint64_t total);

#endif /* CULSE_COMMON_H */
