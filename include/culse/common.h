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
    CULSE_LOG_INFO  = 2,
    CULSE_LOG_DEBUG = 3
} culse_log_level_t;

/* Logging */
void culse_log_set_level(culse_log_level_t level);
void culse_log_msg(culse_log_level_t level, const char *component, const char *fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define CULSE_LOGE(comp, ...) culse_log_msg(CULSE_LOG_ERROR, (comp), __VA_ARGS__)
#define CULSE_LOGW(comp, ...) culse_log_msg(CULSE_LOG_WARN,  (comp), __VA_ARGS__)
#define CULSE_LOGI(comp, ...) culse_log_msg(CULSE_LOG_INFO,  (comp), __VA_ARGS__)
#define CULSE_LOGD(comp, ...) culse_log_msg(CULSE_LOG_DEBUG, (comp), __VA_ARGS__)

/* Clocks (UTC unix seconds / monotonic milliseconds) */
int64_t culse_now_utc_sec(void);
uint64_t culse_now_mono_ms(void);

/* CSPRNG & hex helpers */
culse_err_t culse_random_bytes(uint8_t *dst, size_t len);
culse_err_t culse_hex_encode(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap);
culse_err_t culse_hex_decode(const char *hex, size_t hex_len, uint8_t *dst, size_t dst_cap, size_t *out_len);

#endif /* CULSE_COMMON_H */
