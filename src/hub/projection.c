#include "culse/hub.h"
#include "culse/version.h"

#include "yyjson.h"

#include <stdlib.h>
#include <string.h>

static uint8_t pct_u64(uint64_t used, uint64_t total) {
    if (total == 0ULL) return 0U;
    uint64_t p = (used * 100ULL + (total / 2ULL)) / total;
    return (uint8_t)(p > 100ULL ? 100ULL : p);
}

static bool range_allowed(const char *range, bool is_admin) {
    if (range == NULL) return false;
    if (strcmp(range, "24h") == 0 || strcmp(range, "7d") == 0 || strcmp(range, "30d") == 0) {
        return true;
    }
    if (is_admin && (strcmp(range, "1h") == 0 || strcmp(range, "1y") == 0)) {
        return true;
    }
    return false;
}

char *culse_proj_state_json(culse_hub_t *hub, bool is_admin) {
    if (hub == NULL) return NULL;
    culse_config_t *cfg = culse_hub_config(hub);
    culse_storage_t *db = culse_hub_storage(hub);
    culse_geoip_t *geo  = culse_hub_geoip(hub);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) return NULL;

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_str(doc, root, "version", CULSE_VERSION);
    yyjson_mut_obj_add_bool(doc, root, "is_admin", is_admin);
    yyjson_mut_obj_add_int(doc, root, "server_ts", culse_now_utc_sec());

    yyjson_mut_val *site = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, site, "title", cfg->site_title);
    yyjson_mut_obj_add_str(doc, site, "theme", culse_theme_to_str(cfg->theme));
    yyjson_mut_obj_add_bool(doc, site, "globe_open", cfg->globe_default_open);
    if (is_admin) {
        yyjson_mut_obj_add_str(doc, site, "geoip_mode",
                               cfg->geoip_mode == CULSE_GEOIP_MMDB ? "mmdb" : "manual");
        yyjson_mut_obj_add_str(doc, site, "mmdb_path", cfg->mmdb_path);
        yyjson_mut_obj_add_bool(doc, site, "mmdb_active", culse_geoip_is_mmdb_active(geo));
        yyjson_mut_obj_add_uint(doc, site, "sqlite_bytes", db ? culse_storage_disk_bytes(db) : 0ULL);
        yyjson_mut_obj_add_uint(doc, site, "offline_grace_sec", cfg->offline_grace_sec);
        yyjson_mut_obj_add_uint(doc, site, "traffic_warn_pct", cfg->traffic_warn_pct);
        yyjson_mut_obj_add_uint(doc, site, "expiry_warn_days", cfg->expiry_warn_days);
        yyjson_mut_obj_add_str(doc, site, "telegram_chat_id", cfg->telegram_chat_id);
        yyjson_mut_obj_add_str(doc, site, "webhook_url", cfg->webhook_url);
    }
    yyjson_mut_obj_add_val(doc, root, "site", site);

    /* Read-only TCPing target labels */
    yyjson_mut_val *ptargs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < cfg->ping_count; i++) {
        const culse_ping_cfg_t *p = &cfg->pings[i];
        if (!is_admin && !p->enabled) continue;
        yyjson_mut_val *po = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, po, "id", p->id);
        yyjson_mut_obj_add_str(doc, po, "name", p->name[0] ? p->name : p->host);
        if (is_admin) {
            yyjson_mut_obj_add_str(doc, po, "host", p->host);
            yyjson_mut_obj_add_uint(doc, po, "port", p->port);
            yyjson_mut_obj_add_uint(doc, po, "interval_sec", p->interval_sec);
            yyjson_mut_obj_add_bool(doc, po, "enabled", p->enabled);
        }
        yyjson_mut_arr_append(ptargs, po);
    }
    yyjson_mut_obj_add_val(doc, root, "ping_targets", ptargs);

    /* Nodes allowlist projection */
    yyjson_mut_val *narr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < cfg->node_count; i++) {
        const culse_node_cfg_t *nc = &cfg->nodes[i];
        /* Strict server-side filtering: guests never receive hidden nodes */
        if (!is_admin && nc->hidden) continue;

        culse_node_live_t *lv = culse_hub_find_live(hub, nc->id, false);
        culse_geo_result_t gres;
        culse_geoip_resolve(geo, nc->region, nc->has_coords, nc->lat, nc->lon,
                            (lv != NULL) ? lv->peer_ip : NULL, &gres);

        yyjson_mut_val *no = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, no, "id", nc->id);
        yyjson_mut_obj_add_str(doc, no, "name", nc->name);
        yyjson_mut_obj_add_str(doc, no, "group", nc->group);
        yyjson_mut_obj_add_strcpy(doc, no, "region", gres.region);
        yyjson_mut_obj_add_strcpy(doc, no, "region_name", gres.name);
        if (gres.has_coords) {
            yyjson_mut_obj_add_real(doc, no, "lat", gres.lat);
            yyjson_mut_obj_add_real(doc, no, "lon", gres.lon);
        }
        yyjson_mut_obj_add_bool(doc, no, "online", lv != NULL && lv->online);
        yyjson_mut_obj_add_str(doc, no, "public_remark", nc->public_remark);

        /* Billing cycle usage (publicly visible without price) */
        yyjson_mut_obj_add_str(doc, no, "cycle_mode", culse_billing_mode_to_str(nc->billing_mode));
        yyjson_mut_obj_add_uint(doc, no, "cycle_quota_gb", nc->traffic_quota_gb);
        yyjson_mut_obj_add_uint(doc, no, "reset_day", nc->reset_day);
        uint64_t billed = (lv != NULL) ? culse_ledger_billed_bytes(&lv->ledger, nc->billing_mode) : 0ULL;
        yyjson_mut_obj_add_uint(doc, no, "cycle_used_bytes", billed);

        /* Public telemetry (1% integers + capacities + ZRAM ratio + TCP/UDP + Load + OS) */
        if (lv != NULL && lv->has_hello) {
            yyjson_mut_obj_add_str(doc, no, "os_family", lv->hello.os_family);
            yyjson_mut_obj_add_str(doc, no, "os_full", lv->hello.os_full);
            yyjson_mut_obj_add_str(doc, no, "arch", lv->hello.arch);
            yyjson_mut_obj_add_str(doc, no, "virt", lv->hello.virt);
            yyjson_mut_obj_add_uint(doc, no, "cores", lv->hello.cpu_cores);
            if (is_admin) {
                yyjson_mut_obj_add_str(doc, no, "kernel", lv->hello.kernel);
            }
        }
        if (lv != NULL && lv->has_metrics) {
            const culse_msg_metrics_t *m = &lv->metrics;
            uint32_t cpu_pct = (m->cpu_permille + 5U) / 10U;
            if (cpu_pct > 100U) cpu_pct = 100U;
            yyjson_mut_obj_add_uint(doc, no, "cpu", cpu_pct);
            yyjson_mut_obj_add_uint(doc, no, "ram_pct", pct_u64(m->mem_used_bytes, m->mem_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "ram_used_mb", m->mem_used_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "ram_total_mb", m->mem_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "swap_pct", pct_u64(m->swap_used_bytes, m->swap_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "swap_used_mb", m->swap_used_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "swap_total_mb", m->swap_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_pct", pct_u64(m->zram_orig_bytes, m->zram_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "zram_orig_mb", m->zram_orig_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_compr_mb", m->zram_compr_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_total_mb", m->zram_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "disk_pct", pct_u64(m->disk_used_bytes, m->disk_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "disk_used_gb", m->disk_used_bytes / (1024ULL * 1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "disk_total_gb", m->disk_total_bytes / (1024ULL * 1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "rx_bps", lv->online ? m->net_rx_bps : 0ULL);
            yyjson_mut_obj_add_uint(doc, no, "tx_bps", lv->online ? m->net_tx_bps : 0ULL);
            yyjson_mut_obj_add_real(doc, no, "load1", (double)m->load1_x100 / 100.0);
            yyjson_mut_obj_add_real(doc, no, "load5", (double)m->load5_x100 / 100.0);
            yyjson_mut_obj_add_real(doc, no, "load15", (double)m->load15_x100 / 100.0);
            yyjson_mut_obj_add_uint(doc, no, "tcp", m->tcp_conns);
            yyjson_mut_obj_add_uint(doc, no, "udp", m->udp_conns);
            yyjson_mut_obj_add_uint(doc, no, "uptime", lv->online ? m->uptime_sec : 0ULL);
        }

        yyjson_mut_val *parr = yyjson_mut_arr(doc);
        if (lv != NULL) {
            for (uint8_t j = 0; j < lv->ping_count && j < CULSE_MAX_PING_TARGETS; j++) {
                yyjson_mut_val *po = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_uint(doc, po, "target_id", lv->pings[j].target_id);
                yyjson_mut_obj_add_real(doc, po, "rtt_ms", (double)lv->pings[j].rtt_us / 1000.0);
                yyjson_mut_obj_add_bool(doc, po, "ok", lv->pings[j].ok != 0U);
                yyjson_mut_arr_append(parr, po);
            }
        }
        yyjson_mut_obj_add_val(doc, no, "pings", parr);

        /* Admin-only sensitive metadata (omitted cleanly from Guest JSON) */
        if (is_admin) {
            yyjson_mut_obj_add_bool(doc, no, "hidden", nc->hidden);
            yyjson_mut_obj_add_strcpy(doc, no, "geo_source", gres.source);
            yyjson_mut_obj_add_str(doc, no, "ip", (lv != NULL) ? lv->peer_ip : "");
            yyjson_mut_obj_add_str(doc, no, "price", nc->price);
            yyjson_mut_obj_add_str(doc, no, "expires_at", nc->expires_at);
            yyjson_mut_obj_add_str(doc, no, "private_remark", nc->private_remark);
        }

        yyjson_mut_arr_append(narr, no);
    }
    yyjson_mut_obj_add_val(doc, root, "nodes", narr);

    char *out = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return out;
}

char *culse_proj_history_json(culse_hub_t *hub, const char *node_id,
                              const char *range, bool is_admin, culse_err_t *out_err) {
    if (out_err) *out_err = CULSE_ERR_INVAL;
    if (hub == NULL || node_id == NULL || range == NULL) return NULL;

    if (!range_allowed(range, is_admin)) {
        if (out_err) *out_err = CULSE_ERR_AUTH;
        return NULL;
    }

    culse_config_t *cfg = culse_hub_config(hub);
    const culse_node_cfg_t *found = NULL;
    for (size_t i = 0; i < cfg->node_count; i++) {
        if (strcmp(cfg->nodes[i].id, node_id) == 0) {
            found = &cfg->nodes[i];
            break;
        }
    }
    if (found == NULL || (!is_admin && found->hidden)) {
        if (out_err) *out_err = CULSE_ERR_AUTH;
        return NULL;
    }

    culse_storage_t *db = culse_hub_storage(hub);
    int64_t now = culse_now_utc_sec();

    culse_hist_point_t *mpts = calloc(360U, sizeof(*mpts));
    culse_ping_point_t *ppts = calloc(512U, sizeof(*ppts));
    if (mpts == NULL || ppts == NULL) {
        free(mpts);
        free(ppts);
        if (out_err) *out_err = CULSE_ERR_NOMEM;
        return NULL;
    }

    size_t mcnt = 0, pcnt = 0;
    if (db != NULL) {
        (void)culse_storage_query_metrics(db, node_id, range, now, is_admin, mpts, 360U, &mcnt);
        (void)culse_storage_query_ping(db, node_id, range, now, ppts, 512U, &pcnt);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        free(mpts);
        free(ppts);
        if (out_err) *out_err = CULSE_ERR_NOMEM;
        return NULL;
    }

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "node_id", node_id);
    yyjson_mut_obj_add_str(doc, root, "range", range);
    yyjson_mut_obj_add_bool(doc, root, "fine", is_admin);

    yyjson_mut_val *marr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < mcnt; i++) {
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, o, "ts", mpts[i].ts);
        yyjson_mut_obj_add_real(doc, o, "cpu", (double)mpts[i].cpu_avg / 10.0);
        yyjson_mut_obj_add_uint(doc, o, "mem", mpts[i].mem_avg);
        yyjson_mut_obj_add_uint(doc, o, "zram", mpts[i].zram_avg);
        yyjson_mut_obj_add_uint(doc, o, "swap", mpts[i].swap_avg);
        yyjson_mut_obj_add_uint(doc, o, "rx", mpts[i].rx_avg);
        yyjson_mut_obj_add_uint(doc, o, "tx", mpts[i].tx_avg);
        if (is_admin) {
            yyjson_mut_obj_add_real(doc, o, "cpu_min", (double)mpts[i].cpu_min / 10.0);
            yyjson_mut_obj_add_real(doc, o, "cpu_max", (double)mpts[i].cpu_max / 10.0);
            yyjson_mut_obj_add_uint(doc, o, "mem_min", mpts[i].mem_min);
            yyjson_mut_obj_add_uint(doc, o, "mem_max", mpts[i].mem_max);
            yyjson_mut_obj_add_uint(doc, o, "rx_max", mpts[i].rx_max);
            yyjson_mut_obj_add_uint(doc, o, "tx_max", mpts[i].tx_max);
        }
        yyjson_mut_arr_append(marr, o);
    }
    yyjson_mut_obj_add_val(doc, root, "metrics", marr);

    yyjson_mut_val *parr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < pcnt; i++) {
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, o, "ts", ppts[i].ts);
        yyjson_mut_obj_add_uint(doc, o, "target_id", ppts[i].target_id);
        yyjson_mut_obj_add_real(doc, o, "rtt_ms", (double)ppts[i].rtt_avg_us / 1000.0);
        yyjson_mut_obj_add_real(doc, o, "loss", (double)ppts[i].loss_permille / 10.0);
        if (is_admin) {
            yyjson_mut_obj_add_real(doc, o, "rtt_min", (double)ppts[i].rtt_min_us / 1000.0);
            yyjson_mut_obj_add_real(doc, o, "rtt_max", (double)ppts[i].rtt_max_us / 1000.0);
        }
        yyjson_mut_arr_append(parr, o);
    }
    yyjson_mut_obj_add_val(doc, root, "pings", parr);

    char *out = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    free(mpts);
    free(ppts);
    if (out_err) *out_err = (out != NULL) ? CULSE_OK : CULSE_ERR_NOMEM;
    return out;
}
