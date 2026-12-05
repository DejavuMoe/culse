#include "culse/config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_sanitized(char *dst, size_t dst_cap, const char *src) {
    if (dst == NULL || dst_cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1U < dst_cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '\r' || ch == '\n') continue;
        dst[j++] = (char)ch;
    }
    dst[j] = '\0';
}

static char *trim_inplace(char *s) {
    while (*s != '\0' && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0U && isspace((unsigned char)s[len - 1U])) {
        s[--len] = '\0';
    }
    return s;
}

const char *culse_theme_to_str(culse_theme_t t) {
    switch (t) {
        case CULSE_THEME_LIGHT: return "light";
        case CULSE_THEME_DARK:  return "dark";
        case CULSE_THEME_AUTO:
        default:                return "auto";
    }
}

culse_theme_t culse_theme_from_str(const char *s) {
    if (!s) return CULSE_THEME_AUTO;
    if (strcmp(s, "light") == 0) return CULSE_THEME_LIGHT;
    if (strcmp(s, "dark") == 0 || strcmp(s, "green") == 0 ||
        strcmp(s, "cyan") == 0 || strcmp(s, "amber") == 0) return CULSE_THEME_DARK;
    return CULSE_THEME_AUTO;
}

const char *culse_billing_mode_to_str(culse_billing_mode_t m) {
    switch (m) {
        case CULSE_BILL_OUTBOUND: return "outbound";
        case CULSE_BILL_MAX:      return "max";
        case CULSE_BILL_BOTH:
        default:                  return "both";
    }
}

culse_billing_mode_t culse_billing_mode_from_str(const char *s) {
    if (s != NULL) {
        if (strcmp(s, "outbound") == 0) return CULSE_BILL_OUTBOUND;
        if (strcmp(s, "max") == 0) return CULSE_BILL_MAX;
    }
    return CULSE_BILL_BOTH;
}

int32_t culse_priority_clamp(int64_t v) {
    if (v < (int64_t)CULSE_PRIORITY_MIN) return CULSE_PRIORITY_MIN;
    if (v > (int64_t)CULSE_PRIORITY_MAX) return CULSE_PRIORITY_MAX;
    return (int32_t)v;
}

static const char *const CYCLE_NAMES[] = {
    "month", "quarter", "halfyear", "year", "2year", "3year", "once"
};

const char *culse_bill_cycle_to_str(culse_bill_cycle_t c) {
    size_t i = (size_t)c;
    return i < sizeof(CYCLE_NAMES) / sizeof(CYCLE_NAMES[0]) ? CYCLE_NAMES[i] : CYCLE_NAMES[0];
}

culse_bill_cycle_t culse_bill_cycle_from_str(const char *s) {
    if (s != NULL) {
        for (size_t i = 0; i < sizeof(CYCLE_NAMES) / sizeof(CYCLE_NAMES[0]); i++) {
            if (strcmp(s, CYCLE_NAMES[i]) == 0) return (culse_bill_cycle_t)i;
        }
    }
    return CULSE_CYCLE_MONTH;
}

void culse_currency_normalize(char dst[4], const char *src) {
    static const char *const known[] = { "USD", "CNY", "EUR", "GBP", "JPY" };
    const char *pick = known[0];
    if (src != NULL) {
        for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
            if (strcmp(src, known[i]) == 0) { pick = known[i]; break; }
        }
    }
    memcpy(dst, pick, 4U);
}

unsigned culse_bill_cycle_months(culse_bill_cycle_t c) {
    switch (c) {
        case CULSE_CYCLE_MONTH:    return 1U;
        case CULSE_CYCLE_QUARTER:  return 3U;
        case CULSE_CYCLE_HALFYEAR: return 6U;
        case CULSE_CYCLE_YEAR:     return 12U;
        case CULSE_CYCLE_2YEAR:    return 24U;
        case CULSE_CYCLE_3YEAR:    return 36U;
        case CULSE_CYCLE_ONCE:
        default:                   return 0U;
    }
}

static int days_in_month(int year, int mon) {
    static const int dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (mon == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) return 29;
    return dim[mon - 1];
}

/* Strict YYYY-MM-DD with a real calendar day. */
static bool parse_ymd(const char *s, int *y, int *m, int *d) {
    if (s == NULL || strlen(s) != 10U || s[4] != '-' || s[7] != '-') return false;
    for (size_t i = 0; i < 10U; i++) {
        if (i == 4U || i == 7U) continue;
        if (!isdigit((unsigned char)s[i])) return false;
    }
    *y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    *m = (s[5] - '0') * 10 + (s[6] - '0');
    *d = (s[8] - '0') * 10 + (s[9] - '0');
    if (*y < 1 || *m < 1 || *m > 12 || *d < 1 || *d > days_in_month(*y, *m)) return false;
    return true;
}

bool culse_bill_next_expiry(const char *expires_at, culse_bill_cycle_t cycle,
                            const char *today, char out[11]) {
    int ey, em, ed, ty, tm, td;
    long step = (long)culse_bill_cycle_months(cycle);
    if (out == NULL || step == 0L) return false;
    if (!parse_ymd(expires_at, &ey, &em, &ed) || !parse_ymd(today, &ty, &tm, &td)) return false;
    if (strcmp(expires_at, today) >= 0) return false; /* zero-padded ISO dates order as strings */

    long base = (long)ey * 12L + (long)(em - 1);
    long gap  = ((long)ty * 12L + (long)(tm - 1)) - base;
    long k = gap / step;
    if (k < 1L) k = 1L;
    for (int guard = 0; guard < 4; guard++, k++) {
        long idx = base + k * step;
        int ny = (int)(idx / 12L);
        int nm = (int)(idx % 12L) + 1;
        if (ny > 9999) return false;
        int dim = days_in_month(ny, nm);
        int nd = ed > dim ? dim : ed;
        if (ny > ty || (ny == ty && (nm > tm || (nm == tm && nd >= td)))) {
            out[0] = (char)('0' + ny / 1000);
            out[1] = (char)('0' + (ny / 100) % 10);
            out[2] = (char)('0' + (ny / 10) % 10);
            out[3] = (char)('0' + ny % 10);
            out[4] = '-';
            out[5] = (char)('0' + nm / 10);
            out[6] = (char)('0' + nm % 10);
            out[7] = '-';
            out[8] = (char)('0' + nd / 10);
            out[9] = (char)('0' + nd % 10);
            out[10] = '\0';
            return true;
        }
    }
    return false;
}

/* Days since 1970-01-01 (Howard Hinnant's exact civil-date formula, zero DST/TZ dependence). */
static long days_from_civil(int y, int m, int d) {
    y -= (m <= 2) ? 1 : 0;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097L + (long)doe - 719468L;
}

bool culse_ymd_days_until(const char *expires_at, const char *today, int *out_days) {
    int ey, em, ed, ty, tm, td;
    if (out_days == NULL) return false;
    if (!parse_ymd(expires_at, &ey, &em, &ed) || !parse_ymd(today, &ty, &tm, &td)) return false;
    long diff = days_from_civil(ey, em, ed) - days_from_civil(ty, tm, td);
    *out_days = (int)diff;
    return true;
}

void culse_config_init_defaults(culse_config_t *cfg) {
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    copy_sanitized(cfg->listen_addr, sizeof(cfg->listen_addr), "127.0.0.1");
    cfg->listen_port = 28080U;
    copy_sanitized(cfg->sqlite_path, sizeof(cfg->sqlite_path), "/var/lib/culse/culse.db");
    copy_sanitized(cfg->secrets_file, sizeof(cfg->secrets_file), "/etc/culse/secrets.ini");

    copy_sanitized(cfg->site_title, sizeof(cfg->site_title), "culse");
    cfg->theme = CULSE_THEME_AUTO;
    cfg->globe_default_open = true;
    cfg->offline_grace_sec = 90U;
    cfg->traffic_warn_pct = 85U;
    cfg->expiry_warn_days = 7U;
}

void culse_node_cfg_init(culse_node_cfg_t *node, const char *id) {
    if (node == NULL) return;
    memset(node, 0, sizeof(*node));
    copy_sanitized(node->id, sizeof(node->id), id);
    copy_sanitized(node->name, sizeof(node->name), id);
    culse_currency_normalize(node->currency, NULL);
    node->bill_cycle = CULSE_CYCLE_MONTH;
    node->billing_mode = CULSE_BILL_BOTH;
    node->reset_day = 1U;
    node->auto_renew = true;
}

/*
 * Minimal INI walk: trims, skips blanks and comments, tracks the current section and hands every
 * key/value to `fn`. A section header without ']' is a broken file.
 */
typedef void (*ini_kv_fn)(void *ctx, const char *section, const char *key, const char *value);

static culse_err_t ini_walk(const char *path, ini_kv_fn fn, void *ctx) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return CULSE_ERR_IO;

    char section[96] = "";
    char line[2048];
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *s = trim_inplace(line);
        if (*s == '\0' || *s == '#' || *s == ';') continue;

        if (*s == '[') {
            char *rb = strchr(s, ']');
            if (rb == NULL) { fclose(fp); return CULSE_ERR_PROTO; }
            *rb = '\0';
            copy_sanitized(section, sizeof(section), trim_inplace(s + 1));
            continue;
        }

        char *eq = strchr(s, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        fn(ctx, section, trim_inplace(s), trim_inplace(eq + 1));
    }
    fclose(fp);
    return CULSE_OK;
}

typedef struct {
    culse_config_t *cfg;
    size_t          ignored;
} install_ctx_t;

static void install_kv(void *ctx, const char *section, const char *k, const char *v) {
    install_ctx_t *ic = ctx;
    culse_config_t *cfg = ic->cfg;
    if (strcmp(section, "hub") != 0) {
        ic->ignored++;
    } else if (strcmp(k, "listen_addr") == 0) {
        copy_sanitized(cfg->listen_addr, sizeof(cfg->listen_addr), v);
    } else if (strcmp(k, "listen_port") == 0) {
        unsigned long pv = strtoul(v, NULL, 10);
        if (pv > 0UL && pv <= 65535UL) cfg->listen_port = (uint16_t)pv;
    } else if (strcmp(k, "sqlite_path") == 0) {
        copy_sanitized(cfg->sqlite_path, sizeof(cfg->sqlite_path), v);
    } else if (strcmp(k, "secrets_file") == 0) {
        copy_sanitized(cfg->secrets_file, sizeof(cfg->secrets_file), v);
    } else {
        ic->ignored++;
    }
}

culse_err_t culse_config_load(const char *path, culse_config_t *cfg, size_t *out_ignored) {
    if (out_ignored != NULL) *out_ignored = 0U;
    if (path == NULL || cfg == NULL) return CULSE_ERR_INVAL;
    culse_config_init_defaults(cfg);
    install_ctx_t ic = { .cfg = cfg, .ignored = 0U };
    culse_err_t err = ini_walk(path, install_kv, &ic);
    if (out_ignored != NULL) *out_ignored = ic.ignored;
    return err;
}
