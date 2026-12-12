#include "culse/hub.h"
#include "culse/version.h"

#include "yyjson.h"

#include <stdlib.h>
#include <string.h>

/*
 * Adds a copy of a text value. Text the hub accepts today is valid UTF-8, but a database written by
 * an older version may hold a value cut in the middle of a character, and the writer refuses a
 * document with one: such a value goes out cleaned instead of failing the whole answer.
 */
static void add_text(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const char *s) {
    if (s == NULL) s = "";
    size_t n = strlen(s);
    if (culse_utf8_valid(s, n)) {
        yyjson_mut_obj_add_strncpy(doc, obj, key, s, n);
        return;
    }
    char *clean = malloc(n + 1U);
    if (clean == NULL) {
        yyjson_mut_obj_add_str(doc, obj, key, "");
        return;
    }
    culse_strlcpy_clean(clean, n + 1U, s);
    yyjson_mut_obj_add_strcpy(doc, obj, key, clean);
    free(clean);
}

/* Every visitor gets the same windows; what a guest may not see is decided per node, not per range. */
static bool range_known(const char *range) {
    static const char *const known[] = { "1h", "24h", "7d", "30d", "1y" };
    if (range == NULL) return false;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(range, known[i]) == 0) return true;
    }
    return false;
}

char *culse_proj_state_json_ex(culse_hub_t *hub, bool is_admin, bool include_ping_hist) {
    if (hub == NULL) return NULL;
    culse_config_t *cfg = culse_hub_config(hub);
    culse_geoip_t *geo  = culse_hub_geoip(hub);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) return NULL;

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    if (is_admin) {
        add_text(doc, root, "version", CULSE_VERSION);
    }
    yyjson_mut_obj_add_bool(doc, root, "is_admin", is_admin);
    yyjson_mut_obj_add_int(doc, root, "server_ts", culse_now_utc_sec());

    yyjson_mut_val *site = yyjson_mut_obj(doc);
    add_text(doc, site, "title", cfg->site_title);
    add_text(doc, site, "theme", culse_theme_to_str(cfg->theme));
    yyjson_mut_obj_add_bool(doc, site, "globe_open", cfg->globe_default_open);
    /* Public: the board colours a traffic bar from this, and a visitor must see the same colours the admin does. */
    yyjson_mut_obj_add_uint(doc, site, "traffic_warn_pct", cfg->traffic_warn_pct);
    if (is_admin) {
        char mmdb_path[sizeof(cfg->sqlite_path) + 16U];
        culse_hub_mmdb_path(hub, mmdb_path, sizeof(mmdb_path));
        add_text(doc, site, "mmdb_path", mmdb_path);
        yyjson_mut_obj_add_bool(doc, site, "mmdb_active", culse_geoip_is_mmdb_active(geo));
        add_text(doc, site, "mmdb_url", cfg->mmdb_url);
        char data_dir[sizeof(cfg->sqlite_path)];
        culse_hub_data_dir(hub, data_dir, sizeof(data_dir));
        add_text(doc, site, "data_dir", data_dir);
        culse_fetch_status_t dl;
        culse_hub_mmdb_dl_status(hub, &dl);
        yyjson_mut_val *dlo = yyjson_mut_obj(doc);
        add_text(doc, dlo, "state", culse_fetch_state_str(dl.state));
        yyjson_mut_obj_add_uint(doc, dlo, "received", dl.received);
        yyjson_mut_obj_add_uint(doc, dlo, "total", dl.total);
        add_text(doc, dlo, "error", dl.state == CULSE_FETCH_ERROR ? dl.error : "");
        yyjson_mut_obj_add_val(doc, site, "mmdb_dl", dlo);
        add_text(doc, site, "admin_username", culse_hub_auth(hub)->admin_user);
        yyjson_mut_obj_add_uint(doc, site, "sqlite_bytes", culse_hub_sqlite_bytes(hub));
        yyjson_mut_obj_add_uint(doc, site, "offline_grace_sec", cfg->offline_grace_sec);
        yyjson_mut_obj_add_uint(doc, site, "expiry_warn_days", cfg->expiry_warn_days);
        add_text(doc, site, "telegram_chat_id", cfg->telegram_chat_id);
        yyjson_mut_obj_add_bool(doc, site, "telegram_token_set", culse_hub_auth(hub)->telegram_bot_token[0] != '\0');
        add_text(doc, site, "webhook_url", cfg->webhook_url);
        yyjson_mut_obj_add_bool(doc, site, "webhook_secret_set", culse_hub_auth(hub)->webhook_secret[0] != '\0');
        culse_alert_test_status_t ats;
        culse_hub_alert_test_status(hub, &ats);
        yyjson_mut_val *ato = yyjson_mut_obj(doc);
        add_text(doc, ato, "state", culse_alert_test_state_str(ats.state));
        add_text(doc, ato, "error", ats.state == CULSE_ALERT_TEST_ERROR ? ats.error : "");
        yyjson_mut_obj_add_val(doc, site, "alert_test", ato);
    }
    yyjson_mut_obj_add_val(doc, root, "site", site);

    /* Read-only TCPing target labels */
    yyjson_mut_val *ptargs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < cfg->ping_count; i++) {
        const culse_ping_cfg_t *p = &cfg->pings[i];
        if (!is_admin && !p->enabled) continue;
        yyjson_mut_val *po = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, po, "id", p->id);
        add_text(doc, po, "name", p->name[0] ? p->name : p->host);
        if (is_admin) {
            add_text(doc, po, "host", p->host);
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

        culse_node_live_t *lv = culse_hub_live_for_cfg_idx(hub, i);
        /* The region was resolved by the hub when the agent connected and is stored with the node */
        culse_geo_result_t gres;
        culse_geoip_describe(nc->region, &gres);
        if (nc->has_coords) {
            gres.lat = nc->lat;
            gres.lon = nc->lon;
            gres.has_coords = true;
        }

        yyjson_mut_val *no = yyjson_mut_obj(doc);
        add_text(doc, no, "id", nc->id);
        add_text(doc, no, "name", nc->name);
        /* Display order only: the board sorts by priority descending, then name */
        yyjson_mut_obj_add_int(doc, no, "priority", nc->priority);
        add_text(doc, no, "region", gres.region);
        add_text(doc, no, "region_name", gres.name);
        if (gres.has_coords) {
            yyjson_mut_obj_add_real(doc, no, "lat", gres.lat);
            yyjson_mut_obj_add_real(doc, no, "lon", gres.lon);
        }
        bool online = culse_node_is_online(lv);
        yyjson_mut_obj_add_bool(doc, no, "online", online);
        /* When an offline node last reported, if the hub has ever heard from it */
        if (!online && lv != NULL && lv->last_seen_utc > 0) {
            yyjson_mut_obj_add_int(doc, no, "last_seen", lv->last_seen_utc);
        }
        add_text(doc, no, "public_remark", nc->public_remark);

        /* Billing is public, as on any probe: price, cycle, expiry and cycle usage */
        if (nc->price > 0.0) {
            yyjson_mut_obj_add_real(doc, no, "price", nc->price);
            add_text(doc, no, "currency", nc->currency[0] ? nc->currency : "USD");
        }
        add_text(doc, no, "bill_cycle", culse_bill_cycle_to_str(nc->bill_cycle));
        add_text(doc, no, "expires_at", nc->expires_at);
        add_text(doc, no, "cycle_mode", culse_billing_mode_to_str(nc->billing_mode));
        yyjson_mut_obj_add_uint(doc, no, "cycle_quota_gb", nc->traffic_quota_gb);
        yyjson_mut_obj_add_uint(doc, no, "reset_day", nc->reset_day);
        uint64_t billed = (lv != NULL) ? culse_ledger_billed_bytes(&lv->ledger, nc->billing_mode) : 0ULL;
        yyjson_mut_obj_add_uint(doc, no, "cycle_used_bytes", billed);
        /* This cycle's download and upload, which the billed figure above is made from; the board adds them up */
        yyjson_mut_obj_add_uint(doc, no, "cycle_rx_bytes", (lv != NULL) ? lv->ledger.rx_bytes : 0ULL);
        yyjson_mut_obj_add_uint(doc, no, "cycle_tx_bytes", (lv != NULL) ? lv->ledger.tx_bytes : 0ULL);
        /* Lifetime counters: the same deltas as the cycle ledger, never reset by a rollover */
        yyjson_mut_obj_add_uint(doc, no, "total_rx_bytes", (lv != NULL) ? lv->ledger.total_rx : 0ULL);
        yyjson_mut_obj_add_uint(doc, no, "total_tx_bytes", (lv != NULL) ? lv->ledger.total_tx : 0ULL);

        /* Public telemetry (1% integers + capacities + ZRAM ratio + TCP/UDP + Load + OS) */
        if (lv != NULL && lv->has_hello) {
            add_text(doc, no, "os_family", lv->hello.os_family);
            add_text(doc, no, "os_full", lv->hello.os_full);
            add_text(doc, no, "arch", lv->hello.arch);
            add_text(doc, no, "virt", lv->hello.virt);
            yyjson_mut_obj_add_uint(doc, no, "cores", lv->hello.cpu_cores);
            if (is_admin) {
                add_text(doc, no, "kernel", lv->hello.kernel);
            }
        }
        if (lv != NULL && lv->has_metrics) {
            const culse_msg_metrics_t *m = &lv->metrics;
            uint32_t cpu_pct = (m->cpu_permille + 5U) / 10U;
            if (cpu_pct > 100U) cpu_pct = 100U;
            yyjson_mut_obj_add_uint(doc, no, "cpu", cpu_pct);
            yyjson_mut_obj_add_uint(doc, no, "ram_pct", culse_pct_u64(m->mem_used_bytes, m->mem_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "ram_used_mb", m->mem_used_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "ram_total_mb", m->mem_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "swap_pct", culse_pct_u64(m->swap_used_bytes, m->swap_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "swap_used_mb", m->swap_used_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "swap_total_mb", m->swap_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_pct", culse_pct_u64(m->zram_orig_bytes, m->zram_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "zram_orig_mb", m->zram_orig_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_compr_mb", m->zram_compr_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "zram_orig_bytes", m->zram_orig_bytes);
            yyjson_mut_obj_add_uint(doc, no, "zram_compr_bytes", m->zram_compr_bytes);
            yyjson_mut_obj_add_uint(doc, no, "zram_total_mb", m->zram_total_bytes / (1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "disk_pct", culse_pct_u64(m->disk_used_bytes, m->disk_total_bytes));
            yyjson_mut_obj_add_uint(doc, no, "disk_used_gb", m->disk_used_bytes / (1024ULL * 1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "disk_total_gb", m->disk_total_bytes / (1024ULL * 1024ULL * 1024ULL));
            yyjson_mut_obj_add_uint(doc, no, "rx_bps", online ? m->net_rx_bps : 0ULL);
            yyjson_mut_obj_add_uint(doc, no, "tx_bps", online ? m->net_tx_bps : 0ULL);
            yyjson_mut_obj_add_real(doc, no, "load1", (double)m->load1_x100 / 100.0);
            yyjson_mut_obj_add_real(doc, no, "load5", (double)m->load5_x100 / 100.0);
            yyjson_mut_obj_add_real(doc, no, "load15", (double)m->load15_x100 / 100.0);
            yyjson_mut_obj_add_uint(doc, no, "tcp", m->tcp_conns);
            yyjson_mut_obj_add_uint(doc, no, "udp", m->udp_conns);
            yyjson_mut_obj_add_uint(doc, no, "uptime", online ? m->uptime_sec : 0ULL);
        }

        yyjson_mut_val *parr = yyjson_mut_arr(doc);
        if (lv != NULL) {
            for (size_t k = 0; k < cfg->ping_count; k++) {
                const culse_ping_cfg_t *pc = &cfg->pings[k];
                if (!pc->enabled) continue;
                for (uint8_t j = 0; j < lv->ping_count && j < CULSE_MAX_PING_TARGETS; j++) {
                    if (lv->pings[j].target_id != pc->id) continue;
                    yyjson_mut_val *po = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_uint(doc, po, "target_id", lv->pings[j].target_id);
                    yyjson_mut_obj_add_real(doc, po, "rtt_ms", (double)lv->pings[j].rtt_us / 1000.0);
                    yyjson_mut_obj_add_bool(doc, po, "ok", lv->pings[j].ok != 0U);
                    if (include_ping_hist) {
                        yyjson_mut_val *harr = yyjson_mut_arr(doc);
                        for (uint8_t hi = 0; hi < lv->ping_hist_count && hi < CULSE_MAX_PING_TARGETS; hi++) {
                            if (lv->ping_hist[hi].target_id != pc->id) continue;
                            const culse_ping_hist_t *ph = &lv->ping_hist[hi];
                            for (uint8_t m = 0; m < ph->len && m < CULSE_PING_HIST_CAP; m++) {
                                uint8_t idx = (uint8_t)((ph->head + m) % CULSE_PING_HIST_CAP);
                                yyjson_mut_arr_append(harr, yyjson_mut_sint(doc, ph->rtt_ms[idx]));
                            }
                            break;
                        }
                        yyjson_mut_obj_add_val(doc, po, "hist", harr);
                    }
                    yyjson_mut_arr_append(parr, po);
                    break;
                }
            }
        }
        yyjson_mut_obj_add_val(doc, no, "pings", parr);

        /* Admin-only sensitive metadata (omitted cleanly from Guest JSON) */
        if (is_admin) {
            yyjson_mut_obj_add_bool(doc, no, "hidden", nc->hidden);
            add_text(doc, no, "ip4", (lv != NULL) ? lv->ip4 : "");
            add_text(doc, no, "ip6", (lv != NULL) ? lv->ip6 : "");
            add_text(doc, no, "private_remark", nc->private_remark);
            yyjson_mut_obj_add_bool(doc, no, "auto_renew", nc->auto_renew);
            add_text(doc, no, "agent_version", (lv != NULL && lv->has_hello) ? lv->hello.agent_ver : "");
        }

        yyjson_mut_arr_append(narr, no);
    }
    yyjson_mut_obj_add_val(doc, root, "nodes", narr);

    char *out = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    return out;
}

char *culse_proj_state_json(culse_hub_t *hub, bool is_admin) {
    return culse_proj_state_json_ex(hub, is_admin, true);
}

culse_err_t culse_proj_history_check(culse_hub_t *hub, const char *node_id, const char *range, bool is_admin) {
    if (hub == NULL || node_id == NULL || range == NULL || !range_known(range)) return CULSE_ERR_INVAL;
    const culse_config_t *cfg = culse_hub_config(hub);
    for (size_t i = 0; i < cfg->node_count; i++) {
        if (strcmp(cfg->nodes[i].id, node_id) != 0) continue;
        /* A hidden node answers a guest exactly like a node that does not exist */
        return (!is_admin && cfg->nodes[i].hidden) ? CULSE_ERR_AUTH : CULSE_OK;
    }
    return CULSE_ERR_AUTH;
}

char *culse_proj_history_json(culse_hub_t *hub, const char *node_id,
                              const char *range, bool is_admin, culse_err_t *out_err) {
    culse_err_t chk = culse_proj_history_check(hub, node_id, range, is_admin);
    if (out_err) *out_err = chk;
    if (chk != CULSE_OK) return NULL;

    culse_storage_t *db = culse_hub_storage(hub);
    int64_t now = culse_now_utc_sec();

    culse_hist_point_t *mpts = calloc(360U, sizeof(*mpts));
    culse_ping_point_t *ppts = calloc(1024U, sizeof(*ppts));
    if (mpts == NULL || ppts == NULL) {
        free(mpts);
        free(ppts);
        if (out_err) *out_err = CULSE_ERR_NOMEM;
        return NULL;
    }

    size_t mcnt = 0, pcnt = 0;
    if (db != NULL) {
        (void)culse_storage_query_metrics(db, node_id, range, now, mpts, 360U, &mcnt);
        (void)culse_storage_query_ping(db, node_id, range, now, ppts, 1024U, &pcnt);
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
    add_text(doc, root, "node_id", node_id);
    add_text(doc, root, "range", range);
    yyjson_mut_obj_add_bool(doc, root, "fine", true); /* constant since guests get the full envelope too */
    /* The hub's clock when the window was cut, so a page can lay the points on the same time grid */
    yyjson_mut_obj_add_int(doc, root, "now", now);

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
        yyjson_mut_obj_add_real(doc, o, "cpu_min", (double)mpts[i].cpu_min / 10.0);
        yyjson_mut_obj_add_real(doc, o, "cpu_max", (double)mpts[i].cpu_max / 10.0);
        yyjson_mut_obj_add_uint(doc, o, "mem_min", mpts[i].mem_min);
        yyjson_mut_obj_add_uint(doc, o, "mem_max", mpts[i].mem_max);
        yyjson_mut_obj_add_uint(doc, o, "rx_max", mpts[i].rx_max);
        yyjson_mut_obj_add_uint(doc, o, "tx_max", mpts[i].tx_max);
        yyjson_mut_arr_append(marr, o);
    }
    yyjson_mut_obj_add_val(doc, root, "metrics", marr);

    yyjson_mut_val *parr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < pcnt; i++) {
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_int(doc, o, "ts", ppts[i].ts);
        yyjson_mut_obj_add_uint(doc, o, "target_id", ppts[i].target_id);
        if (ppts[i].loss_permille >= 1000U) {
            /* No probe answered: there is no latency to show, only the loss */
            yyjson_mut_obj_add_uint(doc, o, "loss", 100U);
            yyjson_mut_arr_append(parr, o);
            continue;
        }
        yyjson_mut_obj_add_real(doc, o, "rtt_ms", (double)ppts[i].rtt_avg_us / 1000.0);
        yyjson_mut_obj_add_real(doc, o, "loss", (double)ppts[i].loss_permille / 10.0);
        yyjson_mut_obj_add_real(doc, o, "rtt_min", (double)ppts[i].rtt_min_us / 1000.0);
        yyjson_mut_obj_add_real(doc, o, "rtt_max", (double)ppts[i].rtt_max_us / 1000.0);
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
