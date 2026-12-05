#include "culse/common.h"

#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static culse_log_level_t g_log_level = CULSE_LOG_INFO;

void culse_log_set_level(culse_log_level_t level) {
    g_log_level = level;
}

static const char *level_tag(culse_log_level_t level) {
    switch (level) {
        case CULSE_LOG_ERROR: return "ERR";
        case CULSE_LOG_WARN:  return "WRN";
        case CULSE_LOG_INFO:  return "INF";
        case CULSE_LOG_DEBUG: return "DBG";
        default:              return "UNK";
    }
}

void culse_log_msg(culse_log_level_t level, const char *component, const char *fmt, ...) {
    if (level > g_log_level) {
        return;
    }

    struct timespec ts;
    struct tm tm_utc;
    char tbuf[32];

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 ||
        gmtime_r(&ts.tv_sec, &tm_utc) == NULL ||
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc) == 0) {
        (void)snprintf(tbuf, sizeof(tbuf), "0000-00-00T00:00:00Z");
    }

    fprintf(stderr, "%s [%s] [%s] ", tbuf, level_tag(level), component ? component : "culse");

    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);

    fputc('\n', stderr);
}
