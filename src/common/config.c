#include "culse/config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static bool parse_bool(const char *v, bool fallback) {
    if (strcmp(v, "true") == 0 || strcmp(v, "1") == 0 || strcmp(v, "yes") == 0) return true;
    if (strcmp(v, "false") == 0 || strcmp(v, "0") == 0 || strcmp(v, "no") == 0) return false;
    return fallback;
}

const char *culse_theme_to_str(culse_theme_t t) {
    switch (t) {
        case CULSE_THEME_CYAN:  return "cyan";
        case CULSE_THEME_AMBER: return "amber";
        case CULSE_THEME_GREEN:
        default:                return "green";
    }
}

const char *culse_billing_mode_to_str(culse_billing_mode_t m) {
    switch (m) {
        case CULSE_BILL_OUTBOUND: return "outbound";
        case CULSE_BILL_MAX:      return "max";
        case CULSE_BILL_BOTH:
        default:                  return "both";
    }
}

void culse_config_init_defaults(culse_config_t *cfg) {
    if (cfg == NULL) return;
    memset(cfg, 0, sizeof(*cfg));
    copy_sanitized(cfg->listen_addr, sizeof(cfg->listen_addr), "127.0.0.1");
    cfg->listen_port = 8080U;
    copy_sanitized(cfg->site_title, sizeof(cfg->site_title), "culse");
    cfg->theme = CULSE_THEME_GREEN;
    cfg->globe_default_open = true;
    copy_sanitized(cfg->sqlite_path, sizeof(cfg->sqlite_path), "/var/lib/culse/culse.db");
    copy_sanitized(cfg->secrets_file, sizeof(cfg->secrets_file), "/etc/culse/secrets.ini");

    cfg->geoip_mode = CULSE_GEOIP_MANUAL;
    copy_sanitized(cfg->mmdb_path, sizeof(cfg->mmdb_path), "/var/lib/culse/GeoLite2-Country.mmdb");

    cfg->offline_grace_sec = 90U;
    cfg->traffic_warn_pct = 85U;
    cfg->expiry_warn_days = 7U;
}

static culse_ping_cfg_t *find_or_add_ping(culse_config_t *cfg, uint16_t id) {
    for (size_t i = 0; i < cfg->ping_count; i++) {
        if (cfg->pings[i].id == id) return &cfg->pings[i];
    }
    if (cfg->ping_count >= CULSE_MAX_PING_TARGETS) return NULL;
    culse_ping_cfg_t *p = &cfg->pings[cfg->ping_count++];
    memset(p, 0, sizeof(*p));
    p->id = id;
    p->port = 443U;
    p->interval_sec = 30U;
    p->enabled = true;
    return p;
}

static culse_node_cfg_t *find_or_add_node(culse_config_t *cfg, const char *id) {
    for (size_t i = 0; i < cfg->node_count; i++) {
        if (strcmp(cfg->nodes[i].id, id) == 0) return &cfg->nodes[i];
    }
    if (cfg->node_count >= CULSE_MAX_NODES) return NULL;
    culse_node_cfg_t *n = &cfg->nodes[cfg->node_count++];
    memset(n, 0, sizeof(*n));
    copy_sanitized(n->id, sizeof(n->id), id);
    copy_sanitized(n->name, sizeof(n->name), id);
    copy_sanitized(n->group, sizeof(n->group), "default");
    n->billing_mode = CULSE_BILL_BOTH;
    n->reset_day = 1U;
    return n;
}

culse_err_t culse_config_load(const char *path, culse_config_t *cfg) {
    if (path == NULL || cfg == NULL) return CULSE_ERR_INVAL;
    culse_config_init_defaults(cfg);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        return CULSE_ERR_IO;
    }

    char section[96] = "";
    char line[1024];
    while (fgets(line, sizeof(line), fp) != NULL) {
        /* Strip inline comment only when preceded by nothing or '#'/' ;' at start */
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
        char *k = trim_inplace(s);
        char *v = trim_inplace(eq + 1);

        if (strcmp(section, "hub") == 0) {
            if (strcmp(k, "listen_addr") == 0) copy_sanitized(cfg->listen_addr, sizeof(cfg->listen_addr), v);
            else if (strcmp(k, "listen_port") == 0) {
                unsigned long pv = strtoul(v, NULL, 10);
                if (pv > 0UL && pv <= 65535UL) cfg->listen_port = (uint16_t)pv;
            }
            else if (strcmp(k, "site_title") == 0) copy_sanitized(cfg->site_title, sizeof(cfg->site_title), v);
            else if (strcmp(k, "theme") == 0) {
                if (strcmp(v, "cyan") == 0) cfg->theme = CULSE_THEME_CYAN;
                else if (strcmp(v, "amber") == 0) cfg->theme = CULSE_THEME_AMBER;
                else cfg->theme = CULSE_THEME_GREEN;
            }
            else if (strcmp(k, "globe_default_open") == 0) cfg->globe_default_open = parse_bool(v, true);
            else if (strcmp(k, "sqlite_path") == 0) copy_sanitized(cfg->sqlite_path, sizeof(cfg->sqlite_path), v);
            else if (strcmp(k, "secrets_file") == 0) copy_sanitized(cfg->secrets_file, sizeof(cfg->secrets_file), v);
        } else if (strcmp(section, "geoip") == 0) {
            if (strcmp(k, "mode") == 0) {
                cfg->geoip_mode = (strcmp(v, "mmdb") == 0) ? CULSE_GEOIP_MMDB : CULSE_GEOIP_MANUAL;
            } else if (strcmp(k, "mmdb_path") == 0) {
                copy_sanitized(cfg->mmdb_path, sizeof(cfg->mmdb_path), v);
            }
        } else if (strcmp(section, "alerts") == 0) {
            if (strcmp(k, "offline_grace_sec") == 0) cfg->offline_grace_sec = (uint32_t)strtoul(v, NULL, 10);
            else if (strcmp(k, "traffic_warn_pct") == 0) {
                unsigned long pct = strtoul(v, NULL, 10);
                if (pct >= 1UL && pct <= 100UL) cfg->traffic_warn_pct = (uint8_t)pct;
            }
            else if (strcmp(k, "expiry_warn_days") == 0) cfg->expiry_warn_days = (uint16_t)strtoul(v, NULL, 10);
            else if (strcmp(k, "telegram_chat_id") == 0) copy_sanitized(cfg->telegram_chat_id, sizeof(cfg->telegram_chat_id), v);
            else if (strcmp(k, "webhook_url") == 0) copy_sanitized(cfg->webhook_url, sizeof(cfg->webhook_url), v);
        } else if (strncmp(section, "ping.", 5U) == 0) {
            unsigned long pid = strtoul(section + 5U, NULL, 10);
            if (pid > 0UL && pid <= 65535UL) {
                culse_ping_cfg_t *p = find_or_add_ping(cfg, (uint16_t)pid);
                if (p != NULL) {
                    if (strcmp(k, "name") == 0) copy_sanitized(p->name, sizeof(p->name), v);
                    else if (strcmp(k, "host") == 0) copy_sanitized(p->host, sizeof(p->host), v);
                    else if (strcmp(k, "port") == 0) {
                        unsigned long pv = strtoul(v, NULL, 10);
                        if (pv > 0UL && pv <= 65535UL) p->port = (uint16_t)pv;
                    }
                    else if (strcmp(k, "interval_sec") == 0) {
                        unsigned long iv = strtoul(v, NULL, 10);
                        if (iv >= 5UL && iv <= 3600UL) p->interval_sec = (uint16_t)iv;
                    }
                    else if (strcmp(k, "enabled") == 0) p->enabled = parse_bool(v, true);
                }
            }
        } else if (strncmp(section, "node.", 5U) == 0 && section[5] != '\0') {
            culse_node_cfg_t *n = find_or_add_node(cfg, section + 5U);
            if (n != NULL) {
                if (strcmp(k, "name") == 0) copy_sanitized(n->name, sizeof(n->name), v);
                else if (strcmp(k, "group") == 0) copy_sanitized(n->group, sizeof(n->group), v);
                else if (strcmp(k, "region") == 0) copy_sanitized(n->region, sizeof(n->region), v);
                else if (strcmp(k, "lat") == 0) { n->lat = strtod(v, NULL); n->has_coords = true; }
                else if (strcmp(k, "lon") == 0) { n->lon = strtod(v, NULL); n->has_coords = true; }
                else if (strcmp(k, "hidden") == 0) n->hidden = parse_bool(v, false);
                else if (strcmp(k, "billing_mode") == 0) {
                    if (strcmp(v, "outbound") == 0) n->billing_mode = CULSE_BILL_OUTBOUND;
                    else if (strcmp(v, "max") == 0) n->billing_mode = CULSE_BILL_MAX;
                    else n->billing_mode = CULSE_BILL_BOTH;
                }
                else if (strcmp(k, "traffic_quota_gb") == 0) n->traffic_quota_gb = (uint64_t)strtoull(v, NULL, 10);
                else if (strcmp(k, "reset_day") == 0) {
                    unsigned long rd = strtoul(v, NULL, 10);
                    if (rd >= 1UL && rd <= 28UL) n->reset_day = (uint8_t)rd;
                }
                else if (strcmp(k, "price") == 0) copy_sanitized(n->price, sizeof(n->price), v);
                else if (strcmp(k, "expires_at") == 0) copy_sanitized(n->expires_at, sizeof(n->expires_at), v);
                else if (strcmp(k, "public_remark") == 0) copy_sanitized(n->public_remark, sizeof(n->public_remark), v);
                else if (strcmp(k, "private_remark") == 0) copy_sanitized(n->private_remark, sizeof(n->private_remark), v);
            }
        }
    }

    fclose(fp);
    return CULSE_OK;
}

static void write_kv(FILE *fp, const char *k, const char *v) {
    char clean[256];
    copy_sanitized(clean, sizeof(clean), v);
    fprintf(fp, "%s = %s\n", k, clean);
}

culse_err_t culse_config_save_atomic(const char *path, const culse_config_t *cfg) {
    if (path == NULL || cfg == NULL) return CULSE_ERR_INVAL;

    char tmp_path[512];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return CULSE_ERR_LIMIT;

    FILE *fp = fopen(tmp_path, "w");
    if (fp == NULL) return CULSE_ERR_IO;

    fprintf(fp, "# culse configuration (managed atomically by culse-hub)\n\n");
    fprintf(fp, "[hub]\n");
    write_kv(fp, "listen_addr", cfg->listen_addr);
    fprintf(fp, "listen_port = %u\n", cfg->listen_port);
    write_kv(fp, "site_title", cfg->site_title);
    write_kv(fp, "theme", culse_theme_to_str(cfg->theme));
    fprintf(fp, "globe_default_open = %s\n", cfg->globe_default_open ? "true" : "false");
    write_kv(fp, "sqlite_path", cfg->sqlite_path);
    write_kv(fp, "secrets_file", cfg->secrets_file);

    fprintf(fp, "\n[geoip]\n");
    write_kv(fp, "mode", cfg->geoip_mode == CULSE_GEOIP_MMDB ? "mmdb" : "manual");
    write_kv(fp, "mmdb_path", cfg->mmdb_path);

    fprintf(fp, "\n[alerts]\n");
    fprintf(fp, "offline_grace_sec = %u\n", cfg->offline_grace_sec);
    fprintf(fp, "traffic_warn_pct = %u\n", cfg->traffic_warn_pct);
    fprintf(fp, "expiry_warn_days = %u\n", cfg->expiry_warn_days);
    write_kv(fp, "telegram_chat_id", cfg->telegram_chat_id);
    write_kv(fp, "webhook_url", cfg->webhook_url);

    for (size_t i = 0; i < cfg->ping_count && i < CULSE_MAX_PING_TARGETS; i++) {
        const culse_ping_cfg_t *p = &cfg->pings[i];
        fprintf(fp, "\n[ping.%u]\n", p->id);
        write_kv(fp, "name", p->name);
        write_kv(fp, "host", p->host);
        fprintf(fp, "port = %u\n", p->port);
        fprintf(fp, "interval_sec = %u\n", p->interval_sec);
        fprintf(fp, "enabled = %s\n", p->enabled ? "true" : "false");
    }

    for (size_t i = 0; i < cfg->node_count && i < CULSE_MAX_NODES; i++) {
        const culse_node_cfg_t *nd = &cfg->nodes[i];
        char clean_id[32];
        copy_sanitized(clean_id, sizeof(clean_id), nd->id);
        fprintf(fp, "\n[node.%s]\n", clean_id);
        write_kv(fp, "name", nd->name);
        write_kv(fp, "group", nd->group);
        write_kv(fp, "region", nd->region);
        if (nd->has_coords) {
            fprintf(fp, "lat = %.4f\n", nd->lat);
            fprintf(fp, "lon = %.4f\n", nd->lon);
        }
        fprintf(fp, "hidden = %s\n", nd->hidden ? "true" : "false");
        write_kv(fp, "billing_mode", culse_billing_mode_to_str(nd->billing_mode));
        fprintf(fp, "traffic_quota_gb = %llu\n", (unsigned long long)nd->traffic_quota_gb);
        fprintf(fp, "reset_day = %u\n", nd->reset_day);
        write_kv(fp, "price", nd->price);
        write_kv(fp, "expires_at", nd->expires_at);
        write_kv(fp, "public_remark", nd->public_remark);
        write_kv(fp, "private_remark", nd->private_remark);
    }

    bool ok = !ferror(fp) && (fflush(fp) == 0) && (fsync(fileno(fp)) == 0);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        (void)unlink(tmp_path);
        return CULSE_ERR_IO;
    }
    if (rename(tmp_path, path) != 0) {
        (void)unlink(tmp_path);
        return CULSE_ERR_IO;
    }
    return CULSE_OK;
}
