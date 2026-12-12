/*
 * The back-office routes under /api/admin/ (the route table in http_routes.c lets only admins in),
 * and the jobs some of them start: GeoIP download, alert test, backup.
 */
#include "hub_internal.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char          site_title[64];
    culse_theme_t theme;
    bool          globe_default_open;
    uint32_t      offline_grace_sec;
    uint8_t       traffic_warn_pct;
    uint16_t      expiry_warn_days;
    char          telegram_chat_id[64];
    char          webhook_url[256];
} settings_snapshot_t;

typedef struct {
    size_t           ping_count;
    culse_ping_cfg_t pings[CULSE_MAX_PING_TARGETS];
} pings_snapshot_t;

/* Streams a finished backup file (taking over bfd) as the answer to c */
static void send_backup_file(culse_hub_t *hub, hub_conn_t *c, int bfd) {
    struct stat sb;
    if (fstat(bfd, &sb) != 0 || sb.st_size < 0) {
        close(bfd);
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_read\"}");
        return;
    }
    uint64_t total_len = (uint64_t)sb.st_size;
    char hdr[1536];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: application/octet-stream\r\n"
                      "Content-Length: %llu\r\n"
                      "Content-Disposition: attachment; filename=\"culse-backup.db\"\r\n"
                      "Cache-Control: no-store\r\n"
                      "X-Content-Type-Options: nosniff\r\n"
                      "X-Frame-Options: DENY\r\n"
                      "Referrer-Policy: no-referrer\r\n"
                      "Connection: close\r\n"
                      "\r\n",
                      (unsigned long long)total_len);
    if (hn <= 0 || (size_t)hn >= sizeof(hdr) || !hub_conn_queue_tx(hub, c, (const uint8_t *)hdr, (size_t)hn)) {
        close(bfd);
        hub_conn_close(hub, c);
        return;
    }
    if (total_len > 0ULL) {
        c->stream_fd = bfd;
        c->stream_rem = total_len;
        hub_conn_transition(hub, c, CONN_ST_HTTP_STREAMING);
    } else {
        close(bfd);
        hub_conn_transition(hub, c, CONN_ST_HTTP_DRAINING);
    }
}

/* Answers the admin who asked for a backup once the worker is done; on the loop thread, like every answer */
void hub_poll_backup(culse_hub_t *hub) {
    culse_err_t res = CULSE_ERR_IO;
    if (hub->backup_job == NULL || !culse_storage_backup_poll(hub->backup_job, &res)) return;
    hub_conn_t *c = hub_conn_from_key(hub, hub->backup_conn_key);
    hub->backup_conn_key = 0ULL;
    if (c != NULL && c->state != CONN_ST_HTTP_WAITING) c = NULL;
    /* Opened before the job is released, which removes the file; the descriptor still reads it */
    int bfd = -1;
    if (c != NULL && res == CULSE_OK) bfd = open(culse_storage_backup_path(hub->backup_job), O_RDONLY | O_CLOEXEC);
    culse_storage_backup_release(hub->backup_job);
    hub->backup_job = NULL;
    if (bfd >= 0) {
        send_backup_file(hub, c, bfd);
    } else if (c != NULL) { /* else the admin went away meanwhile */
        hub_send_json(hub, c, 500, "Internal Server Error", NULL,
                      res != CULSE_OK ? "{\"error\":\"backup_failed\"}" : "{\"error\":\"backup_read\"}");
    }
}

/* Takes the outcome of a finished alert test, which admins then see in site.alert_test */
void hub_poll_alert_test(culse_hub_t *hub) {
    if (hub->alert_test == NULL) return;
    culse_alert_test_status_t st;
    culse_alert_test_status(hub->alert_test, &st);
    if (st.state == CULSE_ALERT_TEST_RUNNING) return;
    hub->alert_test_last = st;
    culse_alert_test_release(hub->alert_test);
    hub->alert_test = NULL;
}

/* A field of the alert test's body that is present and not empty replaces the saved value */
static void alert_override(char *dst, size_t cap, yyjson_val *root, const char *key) {
    const char *v = yyjson_get_str(yyjson_obj_get(root, key));
    if (v != NULL && v[0] != '\0') culse_strlcpy_clean(dst, cap, v);
}

/* POST /api/admin/nodes: add a node, or change one */
void hub_admin_node_save(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const char *body = x->body;
    size_t body_len = x->body_len;
    yyjson_doc *doc = hub_read_json(body, body_len);
    if (doc == NULL) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *id = yyjson_get_str(yyjson_obj_get(root, "id"));
    const char *name = yyjson_get_str(yyjson_obj_get(root, "name"));
    /*
     * "create" is the add form. Its id may be left out and is then generated, and an id that
     * is already in use is refused: adding must never overwrite a node that exists.
     */
    bool want_new = yyjson_is_true(yyjson_obj_get(root, "create"));
    char gen_id[NODE_ID_GEN_LEN + 1U];
    if (want_new && (id == NULL || id[0] == '\0') && hub->cfg.node_count < CULSE_MAX_NODES) {
        if (!hub_gen_node_id(hub, gen_id)) {
            yyjson_doc_free(doc);
            hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"id_failed\"}");
            return;
        }
        id = gen_id;
    }
    culse_node_cfg_t *cur = (id != NULL) ? hub_find_node_cfg(hub, id) : NULL;
    if (want_new && cur != NULL) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 409, "Conflict", NULL, "{\"error\":\"id_taken\"}");
        return;
    }
    bool is_new = (cur == NULL);
    if (!hub_node_id_valid(id) ||
        (is_new && hub->cfg.node_count >= CULSE_MAX_NODES)) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_node\"}");
        return;
    }
    /* Checked before anything is applied, so a rejected request changes nothing */
    yyjson_val *prio = yyjson_obj_get(root, "priority");
    if (prio != NULL && !yyjson_is_int(prio)) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_priority\"}");
        return;
    }
    yyjson_val *qgb = yyjson_obj_get(root, "traffic_quota_gb");
    if (qgb != NULL && !(yyjson_is_uint(qgb) && yyjson_get_uint(qgb) <= TRAFFIC_QUOTA_GB_MAX)) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_quota\"}");
        return;
    }

    /* Built on a copy: the node changes in memory only once the database has it */
    culse_node_cfg_t nd;
    if (is_new) culse_node_cfg_init(&nd, id);
    else nd = *cur;
    culse_strlcpy_clean(nd.name, sizeof(nd.name), (name && name[0]) ? name : id);
    if (prio != NULL) {
        nd.priority = yyjson_is_uint(prio)
            ? (yyjson_get_uint(prio) > (uint64_t)CULSE_PRIORITY_MAX ? CULSE_PRIORITY_MAX
                                                                    : (int32_t)yyjson_get_uint(prio))
            : culse_priority_clamp(yyjson_get_sint(prio));
    }
    /* "region" is not read: only the local .mmdb assigns one (refresh_node_geo) */
    yyjson_val *hid = yyjson_obj_get(root, "hidden");
    if (yyjson_is_bool(hid)) nd.hidden = yyjson_get_bool(hid);
    const char *bm = yyjson_get_str(yyjson_obj_get(root, "billing_mode"));
    if (bm) nd.billing_mode = culse_billing_mode_from_str(bm);
    if (qgb != NULL) nd.traffic_quota_gb = yyjson_get_uint(qgb);
    yyjson_val *rday = yyjson_obj_get(root, "reset_day");
    if (yyjson_is_uint(rday)) {
        uint64_t rv = yyjson_get_uint(rday);
        if (rv >= 1ULL && rv <= 28ULL) nd.reset_day = (uint8_t)rv;
    }
    yyjson_val *pr = yyjson_obj_get(root, "price");
    if (yyjson_is_num(pr)) {
        double pv = yyjson_get_num(pr);
        nd.price = (pv > 0.0 && pv <= 1.0e9) ? pv : 0.0;
    }
    const char *cur_code = yyjson_get_str(yyjson_obj_get(root, "currency"));
    if (cur_code) culse_currency_normalize(nd.currency, cur_code);
    const char *cyc = yyjson_get_str(yyjson_obj_get(root, "bill_cycle"));
    if (cyc) nd.bill_cycle = culse_bill_cycle_from_str(cyc);
    const char *ex = yyjson_get_str(yyjson_obj_get(root, "expires_at"));
    if (ex) culse_strlcpy_clean(nd.expires_at, sizeof(nd.expires_at), ex);
    yyjson_val *arn = yyjson_obj_get(root, "auto_renew");
    if (yyjson_is_bool(arn)) nd.auto_renew = yyjson_get_bool(arn);
    const char *pubr = yyjson_get_str(yyjson_obj_get(root, "public_remark"));
    if (pubr) culse_strlcpy_clean(nd.public_remark, sizeof(nd.public_remark), pubr);
    const char *privr = yyjson_get_str(yyjson_obj_get(root, "private_remark"));
    if (privr) culse_strlcpy_clean(nd.private_remark, sizeof(nd.private_remark), privr);
    yyjson_doc_free(doc);

    /*
     * A new node and the hash of its token are one row written in one transaction, so a
     * node never exists without a token or a token without a node.
     */
    char token_plain[128] = "";
    uint8_t token_hash[CULSE_HASH_BYTES];
    if (is_new && (hub->auth.node_secret_count >= CULSE_MAX_NODES ||
                   culse_auth_new_node_token(token_plain, sizeof(token_plain), token_hash) != CULSE_OK)) {
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"token_failed\"}");
        return;
    }
    if (!hub_store_node(hub, &nd, is_new ? token_hash : NULL)) {
        culse_wipe(token_plain, sizeof(token_plain));
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
        return;
    }
    if (is_new) {
        size_t cfg_i = hub->cfg.node_count++;
        cur = &hub->cfg.nodes[cfg_i];
        hub->cfg_live_idx[cfg_i] = -1;
        (void)culse_auth_set_node_token(&hub->auth, nd.id, token_hash);
        culse_wipe(token_hash, sizeof(token_hash));
    }
    *cur = nd;

    yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
    yyjson_mut_doc_set_root(odoc, oroot);
    yyjson_mut_obj_add_bool(odoc, oroot, "ok", true);
    yyjson_mut_obj_add_str(odoc, oroot, "id", cur->id);
    if (token_plain[0] != '\0') {
        yyjson_mut_obj_add_str(odoc, oroot, "token", token_plain);
    }
    char *out = yyjson_mut_write(odoc, 0, NULL);
    yyjson_mut_doc_free(odoc);
    culse_wipe(token_plain, sizeof(token_plain));
    hub_send_json(hub, c, 200, "OK", NULL, out ? out : "{\"ok\":true}");
    free(out);
}

/* POST /api/admin/nodes/<id>/traffic — correct this cycle's and/or the lifetime rx/tx counters */
void hub_admin_node_traffic(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    const char *body = x->body;
    size_t body_len = x->body_len;
    size_t plen_path = strlen(req->path);
    char nid[32];
    size_t idlen = plen_path - 17U - 8U;
    if (idlen >= sizeof(nid)) {
        hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
        return;
    }
    memcpy(nid, req->path + 17U, idlen);
    nid[idlen] = '\0';
    const culse_node_cfg_t *nc = hub_find_node_cfg(hub, nid);
    if (nc == NULL) {
        hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
        return;
    }
    yyjson_doc *doc = hub_read_json(body, body_len);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *rxv = yyjson_obj_get(root, "rx_bytes");
    yyjson_val *txv = yyjson_obj_get(root, "tx_bytes");
    yyjson_val *trv = yyjson_obj_get(root, "total_rx_bytes");
    yyjson_val *ttv = yyjson_obj_get(root, "total_tx_bytes");
    /* Either pair may be left out, but a pair that is named must be complete */
    bool has_cycle = (rxv != NULL || txv != NULL);
    bool has_total = (trv != NULL || ttv != NULL);
    bool cycle_ok = !has_cycle || (yyjson_is_uint(rxv) && yyjson_is_uint(txv));
    bool total_ok = !has_total || (yyjson_is_uint(trv) && yyjson_is_uint(ttv));
    culse_node_live_t *lv = culse_hub_find_live(hub, nid, true);
    if (lv == NULL || (!has_cycle && !has_total) || !cycle_ok || !total_ok) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_traffic\"}");
        return;
    }
    if (has_cycle) {
        culse_ledger_set_usage(&lv->ledger, nid, culse_now_utc_sec(), nc->reset_day,
                               yyjson_get_uint(rxv), yyjson_get_uint(txv));
    }
    if (has_total) {
        culse_ledger_set_total(&lv->ledger, nid, yyjson_get_uint(trv), yyjson_get_uint(ttv));
    }
    lv->ledger_dirty = true;
    yyjson_doc_free(doc);
    CULSE_LOGI("hub", "traffic ledger corrected: node=%s", nid);
    hub_send_json(hub, c, 200, "OK", NULL, "{\"ok\":true}");
}

/*
 * POST /api/admin/nodes/<id>/token — a new agent token for a node whose token leaked. The old
 * one stops working at once and the agent connected with it is dropped; the node keeps its
 * settings and history. The new token is shown once, like the one given at creation.
 */
void hub_admin_node_token(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    size_t plen_path = strlen(req->path);
    char nid[32];
    size_t idlen = plen_path - 17U - 6U;
    const culse_node_cfg_t *nc = NULL;
    if (idlen < sizeof(nid)) {
        memcpy(nid, req->path + 17U, idlen);
        nid[idlen] = '\0';
        nc = hub_find_node_cfg(hub, nid);
    }
    if (nc == NULL) {
        hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"invalid_node\"}");
        return;
    }
    char token_plain[128];
    uint8_t token_hash[CULSE_HASH_BYTES];
    /* The database gets the new hash first: a restart must never bring the old token back */
    bool ok = culse_auth_new_node_token(token_plain, sizeof(token_plain), token_hash) == CULSE_OK &&
              hub_store_node(hub, nc, token_hash) &&
              culse_auth_set_node_token(&hub->auth, nc->id, token_hash) == CULSE_OK;
    culse_wipe(token_hash, sizeof(token_hash));
    if (!ok) {
        culse_wipe(token_plain, sizeof(token_plain));
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"token_failed\"}");
        return;
    }
    for (size_t k = 0; k < CULSE_MAX_CONNS; k++) {
        if (hub->conns[k].state == CONN_ST_WS_AGENT && strcmp(hub->conns[k].node_id, nc->id) == 0) {
            hub_conn_close(hub, &hub->conns[k]);
        }
    }
    CULSE_LOGI("hub", "agent token reissued: node=%s", nc->id);
    char out[192];
    int on = snprintf(out, sizeof(out), "{\"ok\":true,\"token\":\"%s\"}", token_plain);
    culse_wipe(token_plain, sizeof(token_plain));
    if (on <= 0 || (size_t)on >= sizeof(out)) {
        culse_wipe(out, sizeof(out));
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"token_failed\"}");
        return;
    }
    hub_send_json(hub, c, 200, "OK", "Cache-Control: no-store\r\n", out);
    culse_wipe(out, sizeof(out));
}

/* DELETE /api/admin/nodes/<id> */
void hub_admin_node_delete(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    const char *id = req->path + 17U;
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        if (strcmp(hub->cfg.nodes[i].id, id) == 0) {
            if (hub->storage != NULL && culse_storage_node_delete(hub->storage, id) != CULSE_OK) {
                hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                return;
            }
            hub_refresh_sqlite_bytes(hub);
            if (i + 1U < hub->cfg.node_count) {
                memmove(&hub->cfg.nodes[i], &hub->cfg.nodes[i + 1U],
                        (hub->cfg.node_count - i - 1U) * sizeof(hub->cfg.nodes[0]));
            }
            hub->cfg.node_count--;
            (void)culse_auth_revoke_node_token(&hub->auth, id);
            for (size_t k = 0; k < CULSE_MAX_CONNS; k++) {
                if (hub->conns[k].state == CONN_ST_WS_AGENT && strcmp(hub->conns[k].node_id, id) == 0) {
                    hub_conn_close_ex(hub, &hub->conns[k], false);
                }
            }
            hub_forget_node(hub, id);
            hub_send_json(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }
    }
    hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
}

/* POST /api/admin/settings */
void hub_admin_settings(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    const char *body = x->body;
    size_t body_len = x->body_len;
    yyjson_doc *doc = hub_read_json(body, body_len);
    if (doc == NULL) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    /* Checked before anything is applied, so a rejected request changes nothing */
    yyjson_val *auv = yyjson_obj_get(root, "admin_username");
    const char *new_user = yyjson_get_str(auv);
    if (auv != NULL && !culse_auth_username_valid(new_user)) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_username\"}");
        return;
    }
    /*
     * Changing the credentials takes the current password, so a session left open (or
     * taken over) cannot lock the admin out. Checked before anything is applied.
     */
    const char *new_pw = yyjson_get_str(yyjson_obj_get(root, "new_password"));
    bool user_change = new_user != NULL && strcmp(new_user, hub->auth.admin_user) != 0;
    bool pw_change = new_pw != NULL && new_pw[0] != '\0';
    if (user_change || pw_change) {
        if (hub_kdf_defer(hub, c)) {
            yyjson_doc_free(doc);
            return;
        }
        char client_ip[64];
        hub_req_client_ip(c, req, client_ip, sizeof(client_ip));
        uint64_t kdf_runs = hub->auth.kdf_runs;
        culse_err_t verr = culse_auth_verify_password(
            &hub->auth, client_ip, yyjson_get_str(yyjson_obj_get(root, "current_password")));
        hub_kdf_note(hub, kdf_runs);
        if (verr != CULSE_OK) {
            yyjson_doc_free(doc);
            if (verr == CULSE_ERR_LIMIT) {
                hub_send_json(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"rate_limited\"}");
            } else {
                hub_send_json(hub, c, 403, "Forbidden", NULL, "{\"error\":\"invalid_current_password\"}");
            }
            return;
        }
    }
    /* Stack snapshot of only the editable settings fields (~400 B instead of 115 KiB) */
    settings_snapshot_t prev;
    memcpy(prev.site_title, hub->cfg.site_title, sizeof(prev.site_title));
    prev.theme              = hub->cfg.theme;
    prev.globe_default_open = hub->cfg.globe_default_open;
    prev.offline_grace_sec  = hub->cfg.offline_grace_sec;
    prev.traffic_warn_pct   = hub->cfg.traffic_warn_pct;
    prev.expiry_warn_days   = hub->cfg.expiry_warn_days;
    memcpy(prev.telegram_chat_id, hub->cfg.telegram_chat_id, sizeof(prev.telegram_chat_id));
    memcpy(prev.webhook_url, hub->cfg.webhook_url, sizeof(prev.webhook_url));

    const char *st = yyjson_get_str(yyjson_obj_get(root, "site_title"));
    if (st && st[0]) culse_strlcpy_clean(hub->cfg.site_title, sizeof(hub->cfg.site_title), st);
    const char *th = yyjson_get_str(yyjson_obj_get(root, "theme"));
    if (th) hub->cfg.theme = culse_theme_from_str(th);
    yyjson_val *go = yyjson_obj_get(root, "globe_open");
    if (yyjson_is_bool(go)) hub->cfg.globe_default_open = yyjson_get_bool(go);
    /* GeoIP has nothing to set here: one fixed file, replaced through /api/admin/geoip/download */
    const char *chat = yyjson_get_str(yyjson_obj_get(root, "telegram_chat_id"));
    if (chat) culse_strlcpy_clean(hub->cfg.telegram_chat_id, sizeof(hub->cfg.telegram_chat_id), chat);
    const char *wh = yyjson_get_str(yyjson_obj_get(root, "webhook_url"));
    if (wh) culse_strlcpy_clean(hub->cfg.webhook_url, sizeof(hub->cfg.webhook_url), wh);
    yyjson_val *og = yyjson_obj_get(root, "offline_grace_sec");
    if (yyjson_is_uint(og)) {
        uint64_t v = yyjson_get_uint(og);
        hub->cfg.offline_grace_sec = (uint32_t)(v > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : v);
    }
    yyjson_val *tw = yyjson_obj_get(root, "traffic_warn_pct");
    if (yyjson_is_uint(tw) && yyjson_get_uint(tw) <= 100ULL) hub->cfg.traffic_warn_pct = (uint8_t)yyjson_get_uint(tw);
    yyjson_val *ew = yyjson_obj_get(root, "expiry_warn_days");
    if (yyjson_is_uint(ew)) {
        uint64_t v = yyjson_get_uint(ew);
        hub->cfg.expiry_warn_days = (uint16_t)(v > 65535ULL ? 65535ULL : v);
    }

    if (!hub_store_settings(hub)) {
        memcpy(hub->cfg.site_title, prev.site_title, sizeof(prev.site_title));
        hub->cfg.theme              = prev.theme;
        hub->cfg.globe_default_open = prev.globe_default_open;
        hub->cfg.offline_grace_sec  = prev.offline_grace_sec;
        hub->cfg.traffic_warn_pct   = prev.traffic_warn_pct;
        hub->cfg.expiry_warn_days   = prev.expiry_warn_days;
        memcpy(hub->cfg.telegram_chat_id, prev.telegram_chat_id, sizeof(prev.telegram_chat_id));
        memcpy(hub->cfg.webhook_url, prev.webhook_url, sizeof(prev.webhook_url));
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
        return;
    }

    /* Credentials stay in the 0600 secrets file, never in the database; strip CR/LF/ctrl */
    const char *tg_tok = yyjson_get_str(yyjson_obj_get(root, "telegram_bot_token"));
    const char *wh_sec = yyjson_get_str(yyjson_obj_get(root, "webhook_secret"));
    bool auth_ok = true;

    if (tg_tok != NULL || wh_sec != NULL) {
        char prev_tg[sizeof(hub->auth.telegram_bot_token)];
        char prev_wh[sizeof(hub->auth.webhook_secret)];
        memcpy(prev_tg, hub->auth.telegram_bot_token, sizeof(prev_tg));
        memcpy(prev_wh, hub->auth.webhook_secret, sizeof(prev_wh));
        if (tg_tok != NULL) culse_strlcpy_clean(hub->auth.telegram_bot_token, sizeof(hub->auth.telegram_bot_token), tg_tok);
        if (wh_sec != NULL) culse_strlcpy_clean(hub->auth.webhook_secret, sizeof(hub->auth.webhook_secret), wh_sec);
        if (culse_auth_save(&hub->auth) != CULSE_OK) {
            memcpy(hub->auth.telegram_bot_token, prev_tg, sizeof(prev_tg));
            memcpy(hub->auth.webhook_secret, prev_wh, sizeof(prev_wh));
            auth_ok = false;
        }
        culse_wipe(prev_tg, sizeof(prev_tg));
        culse_wipe(prev_wh, sizeof(prev_wh));
    }
    if (auth_ok && user_change) {
        if (culse_auth_set_username(&hub->auth, new_user) == CULSE_OK) {
            CULSE_LOGI("hub", "admin username changed");
        } else {
            auth_ok = false;
        }
    }
    if (auth_ok && pw_change) {
        if (culse_auth_set_password(&hub->auth, new_pw) != CULSE_OK) {
            auth_ok = false;
        }
    }

    yyjson_doc_free(doc);
    if (!auth_ok) {
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
        return;
    }
    hub_send_json(hub, c, 200, "OK", NULL, "{\"ok\":true}");
}

/* POST /api/admin/geoip/download — fetch a .mmdb from a direct link into the data directory */
void hub_admin_geoip_download(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const char *body = x->body;
    size_t body_len = x->body_len;
    yyjson_doc *doc = hub_read_json(body, body_len);
    if (doc == NULL) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
        return;
    }
    const char *url = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "url"));
    culse_err_t uerr = culse_fetch_url_check(url);
    if (uerr != CULSE_OK) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL,
                      uerr == CULSE_ERR_UNSUPPORTED ? "{\"error\":\"https_unsupported\"}"
                                                    : "{\"error\":\"invalid_url\"}");
        return;
    }
    hub_poll_mmdb_download(hub); /* settle a transfer that finished since the last tick */
    if (hub->mmdb_state == MMDB_ST_DOWNLOADING) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 409, "Conflict", NULL, "{\"error\":\"download_running\"}");
        return;
    }
    char dest[sizeof(hub->cfg.sqlite_path) + 16U];
    culse_hub_mmdb_path(hub, dest, sizeof(dest));
    culse_fetch_t *job = NULL;
    culse_err_t serr = (dest[0] != '\0') ? culse_fetch_start(url, dest, &job) : CULSE_ERR_LIMIT;
    yyjson_doc_free(doc);
    if (serr != CULSE_OK) {
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"download_start_failed\"}");
        return;
    }
    culse_fetch_release(hub->mmdb_fetch);
    hub->mmdb_fetch = job;
    hub->mmdb_state = MMDB_ST_DOWNLOADING;
    memset(&hub->mmdb_last_st, 0, sizeof(hub->mmdb_last_st));
    CULSE_LOGI("hub", "mmdb download started -> %s", dest);
    hub_send_json(hub, c, 202, "Accepted", NULL, "{\"ok\":true}");
}

/* POST /api/admin/pings: the TCPing targets, replaced as a whole */
void hub_admin_pings(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const char *body = x->body;
    size_t body_len = x->body_len;
    yyjson_doc *doc = hub_read_json(body, body_len);
    if (doc == NULL) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
        return;
    }
    yyjson_val *arr = yyjson_obj_get(yyjson_doc_get_root(doc), "targets");
    if (!yyjson_is_arr(arr)) {
        yyjson_doc_free(doc);
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_targets\"}");
        return;
    }
    pings_snapshot_t prev;
    prev.ping_count = hub->cfg.ping_count;
    memcpy(prev.pings, hub->cfg.pings, sizeof(prev.pings));

    hub->cfg.ping_count = 0U;
    size_t idx, max;
    yyjson_val *item;
    yyjson_arr_foreach(arr, idx, max, item) {
        if (hub->cfg.ping_count >= CULSE_MAX_PING_TARGETS) break;
        const char *host = yyjson_get_str(yyjson_obj_get(item, "host"));
        uint64_t port = yyjson_get_uint(yyjson_obj_get(item, "port"));
        if (!host || !host[0] || port == 0ULL || port > 65535ULL) continue;
        /* The id keys the stored history and the table row; a repeated one is dropped */
        uint64_t tid = yyjson_get_uint(yyjson_obj_get(item, "id"));
        if (tid > 65535ULL) tid = 0ULL;
        bool repeat = false;
        for (size_t k = 0; tid != 0ULL && k < hub->cfg.ping_count; k++) {
            if (hub->cfg.pings[k].id == (uint16_t)tid) repeat = true;
        }
        if (repeat) continue;
        culse_ping_cfg_t *p = &hub->cfg.pings[hub->cfg.ping_count++];
        memset(p, 0, sizeof(*p));
        p->id = (uint16_t)tid;
        const char *nm = yyjson_get_str(yyjson_obj_get(item, "name"));
        culse_strlcpy_clean(p->name, sizeof(p->name), (nm && nm[0]) ? nm : host);
        culse_strlcpy_clean(p->host, sizeof(p->host), host);
        p->port = (uint16_t)port;
        uint64_t iv = yyjson_get_uint(yyjson_obj_get(item, "interval_sec"));
        p->interval_sec = (uint16_t)((iv >= 5ULL && iv <= 3600ULL) ? iv : 30ULL);
        yyjson_val *en = yyjson_obj_get(item, "enabled");
        p->enabled = yyjson_is_bool(en) ? yyjson_get_bool(en) : true;
    }
    yyjson_doc_free(doc);
    /*
     * Targets sent without an id get the lowest one that neither this list nor the one it
     * replaces uses: a new target never takes over the id, and with it the history, of a
     * target removed in the same save.
     */
    for (size_t i = 0; i < hub->cfg.ping_count; i++) {
        if (hub->cfg.pings[i].id != 0U) continue;
        for (uint16_t cand = 1U; cand != 0U; cand++) {
            bool taken = false;
            for (size_t k = 0; k < hub->cfg.ping_count; k++) {
                if (hub->cfg.pings[k].id == cand) { taken = true; break; }
            }
            for (size_t k = 0; !taken && k < prev.ping_count; k++) {
                if (prev.pings[k].id == cand) taken = true;
            }
            if (!taken) { hub->cfg.pings[i].id = cand; break; }
        }
    }
    if (!hub_store_pings(hub)) {
        hub->cfg.ping_count = prev.ping_count;
        memcpy(hub->cfg.pings, prev.pings, sizeof(prev.pings));
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
        return;
    }
    hub_forget_unknown_ping_samples(hub);
    hub_push_ping_config_all(hub);
    hub_send_json(hub, c, 200, "OK", NULL, "{\"ok\":true}");
}

/*
 * POST /api/admin/alerts/test — sends a test message with the saved channels, or with the
 * values in the body (unsaved form fields; absent or empty means the saved one). Nothing in
 * the body is saved. The outcome shows in site.alert_test for admins.
 */
void hub_admin_alert_test(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const char *body = x->body;
    size_t body_len = x->body_len;
    culse_alert_cfg_t ac = hub_build_alert_cfg(hub);
    if (body_len > 0U) {
        yyjson_doc *doc = hub_read_json(body, body_len);
        yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
        if (!yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            culse_wipe(&ac, sizeof(ac));
            hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
            return;
        }
        alert_override(ac.tg_bot_token, sizeof(ac.tg_bot_token), root, "telegram_bot_token");
        alert_override(ac.tg_chat_id, sizeof(ac.tg_chat_id), root, "telegram_chat_id");
        alert_override(ac.webhook_url, sizeof(ac.webhook_url), root, "webhook_url");
        alert_override(ac.webhook_secret, sizeof(ac.webhook_secret), root, "webhook_secret");
        yyjson_doc_free(doc);
    }
    if (!culse_alert_cfg_has_channel(&ac)) {
        culse_wipe(&ac, sizeof(ac));
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"no_channel\"}");
        return;
    }
    hub_poll_alert_test(hub); /* settle a test that finished since the last tick */
    if (hub->alert_test != NULL) {
        culse_wipe(&ac, sizeof(ac));
        hub_send_json(hub, c, 409, "Conflict", NULL, "{\"error\":\"test_running\"}");
        return;
    }
    culse_err_t terr = culse_alert_test_start(&ac, &hub->alert_test);
    culse_wipe(&ac, sizeof(ac));
    if (terr != CULSE_OK) {
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"test_start_failed\"}");
        return;
    }
    memset(&hub->alert_test_last, 0, sizeof(hub->alert_test_last));
    hub_send_json(hub, c, 200, "OK", NULL, "{\"ok\":true}");
}

/* GET /api/admin/backup: a consistent copy of the database, made off the loop */
void hub_admin_backup(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    (void)x;
    hub_poll_backup(hub); /* settle one that finished since the last tick */
    if (hub->backup_job != NULL) {
        hub_send_json(hub, c, 409, "Conflict", NULL, "{\"error\":\"backup_running\"}");
        return;
    }
    char ddir[sizeof(hub->cfg.sqlite_path)];
    culse_hub_data_dir(hub, ddir, sizeof(ddir));
    char bpath[320];
    uint32_t seq = ++hub->backup_seq;
    int bn = snprintf(bpath, sizeof(bpath), "%s%s.culse-backup-%ld-%u.db",
                      ddir[0] ? ddir : "/tmp",
                      (ddir[0] && strcmp(ddir, "/") == 0) ? "" : "/",
                      (long)getpid(), seq);
    if (bn < 0 || (size_t)bn >= sizeof(bpath)) {
        (void)snprintf(bpath, sizeof(bpath), "/tmp/.culse-backup-%ld-%u.db", (long)getpid(), seq);
    }
    (void)unlink(bpath);
    /* VACUUM INTO takes as long as the database is big: it runs in a worker, and the answer follows */
    culse_backup_job_t *job = NULL;
    if (hub->storage == NULL || culse_storage_backup_start(hub->storage, bpath, &job) != CULSE_OK) {
        (void)unlink(bpath);
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_failed\"}");
        return;
    }
    hub->backup_job = job;
    hub->backup_conn_key = hub_conn_key(hub, c);
    hub_conn_transition(hub, c, CONN_ST_HTTP_WAITING);
    hub_poll_backup(hub); /* an in-memory database is copied already */
}
