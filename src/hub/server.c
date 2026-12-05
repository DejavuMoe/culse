#include "culse/hub.h"
#include "culse/http.h"
#include "culse/version.h"
#include "culse/ws.h"

#include "yyjson.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CULSE_HTTP_MAX_BODY   32768U
#define CULSE_CONN_RX_CAP     (CULSE_MAX_FRAME_BYTES + 2048U)
#define CULSE_CONN_TX_CAP     (256U * 1024U)
#define CULSE_MAX_ANON_WS     48U

typedef enum {
    CONN_UNUSED = 0,
    CONN_HTTP,
    CONN_WS_AGENT,
    CONN_WS_LIVE
} conn_kind_t;

typedef struct {
    int         fd;
    conn_kind_t kind;
    bool        is_admin;
    bool        close_after_tx;
    char        peer_ip[64];
    char        node_id[32];
    uint64_t    last_rx_ms;

    uint8_t    *rx;
    size_t      rx_len;
    uint8_t    *tx;
    size_t      tx_len;
    size_t      tx_off;
} hub_conn_t;

struct culse_hub {
    char             config_path[256];
    culse_config_t   cfg;
    culse_auth_t     auth;
    culse_storage_t *storage;
    culse_geoip_t   *geoip;

    size_t           live_count;
    culse_node_live_t live[CULSE_MAX_NODES];

    culse_metric_row_t flush_metrics[CULSE_FLUSH_METRICS_CAP];
    size_t             flush_metric_cnt;
    culse_ping_row_t   flush_pings[CULSE_FLUSH_PINGS_CAP];
    size_t             flush_ping_cnt;

    int              listen_fd;
    uint16_t         bound_port;
    int              epfd;
    hub_conn_t       conns[CULSE_MAX_CONNS];
    uint32_t         wire_seq;

    uint64_t         last_broadcast_ms;
    uint64_t         last_flush_ms;
    int64_t          last_rollup_utc;
};

static void copy_str(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0U) return;
    if (src == NULL) { dst[0] = '\0'; return; }
    size_t n = strnlen(src, cap - 1U);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static culse_alert_cfg_t build_alert_cfg(const culse_hub_t *hub) {
    culse_alert_cfg_t ac;
    memset(&ac, 0, sizeof(ac));
    copy_str(ac.tg_bot_token, sizeof(ac.tg_bot_token), hub->auth.telegram_bot_token);
    copy_str(ac.tg_chat_id, sizeof(ac.tg_chat_id), hub->cfg.telegram_chat_id);
    copy_str(ac.webhook_url, sizeof(ac.webhook_url), hub->cfg.webhook_url);
    copy_str(ac.webhook_secret, sizeof(ac.webhook_secret), hub->auth.webhook_secret);
    return ac;
}

culse_config_t  *culse_hub_config(culse_hub_t *hub)  { return hub ? &hub->cfg : NULL; }
culse_auth_t    *culse_hub_auth(culse_hub_t *hub)    { return hub ? &hub->auth : NULL; }
culse_storage_t *culse_hub_storage(culse_hub_t *hub) { return hub ? hub->storage : NULL; }
culse_geoip_t   *culse_hub_geoip(culse_hub_t *hub)   { return hub ? hub->geoip : NULL; }
uint16_t         culse_hub_port(const culse_hub_t *hub) { return hub ? hub->bound_port : 0U; }

culse_node_live_t *culse_hub_find_live(culse_hub_t *hub, const char *node_id, bool create) {
    if (hub == NULL || node_id == NULL || node_id[0] == '\0') return NULL;
    for (size_t i = 0; i < hub->live_count; i++) {
        if (strcmp(hub->live[i].node_id, node_id) == 0) {
            return &hub->live[i];
        }
    }
    if (!create || hub->live_count >= CULSE_MAX_NODES) return NULL;
    culse_node_live_t *lv = &hub->live[hub->live_count++];
    memset(lv, 0, sizeof(*lv));
    copy_str(lv->node_id, sizeof(lv->node_id), node_id);
    if (hub->storage != NULL) {
        (void)culse_storage_load_ledger(hub->storage, node_id, &lv->ledger);
    }
    return lv;
}

static culse_node_cfg_t *find_node_cfg(culse_hub_t *hub, const char *node_id) {
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        if (strcmp(hub->cfg.nodes[i].id, node_id) == 0) {
            return &hub->cfg.nodes[i];
        }
    }
    return NULL;
}

static void conn_update_epoll(culse_hub_t *hub, hub_conn_t *c) {
    if (hub->epfd < 0 || c->fd < 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | ((c->tx_len > c->tx_off) ? EPOLLOUT : 0U);
    ev.data.ptr = c;
    (void)epoll_ctl(hub->epfd, EPOLL_CTL_MOD, c->fd, &ev);
}

static void conn_close(culse_hub_t *hub, hub_conn_t *c) {
    if (c == NULL || c->kind == CONN_UNUSED) return;
    if (c->kind == CONN_WS_AGENT && c->node_id[0] != '\0') {
        culse_node_live_t *lv = culse_hub_find_live(hub, c->node_id, false);
        if (lv != NULL) {
            lv->online = false;
            lv->disconnected_at = culse_now_utc_sec();
            CULSE_LOGI("hub", "agent disconnected: node=%s", c->node_id);
        }
    }
    if (c->fd >= 0) {
        if (hub->epfd >= 0) (void)epoll_ctl(hub->epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
    }
    free(c->rx);
    free(c->tx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static bool conn_queue_tx(culse_hub_t *hub, hub_conn_t *c, const uint8_t *data, size_t len) {
    if (len == 0U) return true;
    /* Compact already-sent prefix */
    if (c->tx_off > 0U) {
        size_t rem = c->tx_len - c->tx_off;
        if (rem > 0U) memmove(c->tx, c->tx + c->tx_off, rem);
        c->tx_len = rem;
        c->tx_off = 0U;
    }
    if (c->tx_len + len > CULSE_CONN_TX_CAP) {
        return false;
    }
    memcpy(c->tx + c->tx_len, data, len);
    c->tx_len += len;
    conn_update_epoll(hub, c);
    return true;
}

static bool conn_send_ws(culse_hub_t *hub, hub_conn_t *c, uint8_t opcode,
                         const uint8_t *payload, size_t len) {
    uint8_t *frame = malloc(CULSE_WS_MAX_HDR_BYTES + len);
    if (frame == NULL) return false;
    size_t flen = 0;
    culse_err_t err = culse_ws_encode_frame(opcode, true, false, payload, len,
                                            frame, CULSE_WS_MAX_HDR_BYTES + len, &flen);
    bool ok = (err == CULSE_OK) && conn_queue_tx(hub, c, frame, flen);
    free(frame);
    return ok;
}

static void send_http_resp(culse_hub_t *hub, hub_conn_t *c,
                           int status, const char *status_text,
                           const char *content_type,
                           const char *extra_headers,
                           const uint8_t *body, size_t body_len) {
    char hdr[1536];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "X-Content-Type-Options: nosniff\r\n"
                      "X-Frame-Options: DENY\r\n"
                      "Referrer-Policy: no-referrer\r\n"
                      "Content-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; connect-src 'self' ws: wss:\r\n"
                      "%s"
                      "Connection: close\r\n"
                      "\r\n",
                      status, status_text, content_type, body_len,
                      extra_headers ? extra_headers : "");
    if (hn > 0 && (size_t)hn < sizeof(hdr)) {
        (void)conn_queue_tx(hub, c, (const uint8_t *)hdr, (size_t)hn);
        if (body != NULL && body_len > 0U) {
            (void)conn_queue_tx(hub, c, body, body_len);
        }
    }
    c->close_after_tx = true;
}

static void send_json_str(culse_hub_t *hub, hub_conn_t *c, int status, const char *st_text,
                          const char *extra_headers, const char *json) {
    send_http_resp(hub, c, status, st_text, "application/json; charset=utf-8",
                   extra_headers, (const uint8_t *)json, strlen(json));
}

static void build_ping_config_msg(const culse_hub_t *hub, culse_msg_ping_config_t *out) {
    memset(out, 0, sizeof(*out));
    for (size_t i = 0; i < hub->cfg.ping_count && out->count < CULSE_MAX_PING_TARGETS; i++) {
        const culse_ping_cfg_t *p = &hub->cfg.pings[i];
        if (!p->enabled || p->host[0] == '\0' || p->port == 0U) continue;
        culse_ping_target_wire_t *dst = &out->items[out->count++];
        dst->target_id = p->id;
        dst->port = p->port;
        dst->interval_sec = p->interval_sec ? p->interval_sec : 30U;
        copy_str(dst->host, sizeof(dst->host), p->host);
    }
}

static void push_ping_config_to_agent(culse_hub_t *hub, hub_conn_t *c) {
    culse_msg_ping_config_t pcfg;
    build_ping_config_msg(hub, &pcfg);
    uint8_t wbuf[1536];
    size_t wlen = 0;
    if (culse_wire_encode_ping_config(++hub->wire_seq, &pcfg, wbuf, sizeof(wbuf), &wlen) == CULSE_OK) {
        (void)conn_send_ws(hub, c, CULSE_WS_OP_BINARY, wbuf, wlen);
    }
}

static void push_ping_config_to_all_agents(culse_hub_t *hub) {
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (hub->conns[i].kind == CONN_WS_AGENT) {
            push_ping_config_to_agent(hub, &hub->conns[i]);
        }
    }
}

culse_err_t culse_hub_flush_now(culse_hub_t *hub) {
    if (hub == NULL || hub->storage == NULL) return CULSE_OK;

    culse_traffic_ledger_t dirty[CULSE_MAX_NODES];
    size_t dcnt = 0;
    for (size_t i = 0; i < hub->live_count; i++) {
        if (hub->live[i].ledger_dirty) {
            dirty[dcnt++] = hub->live[i].ledger;
            hub->live[i].ledger_dirty = false;
        }
    }

    culse_err_t err = culse_storage_flush_batch(
        hub->storage,
        hub->flush_metrics, hub->flush_metric_cnt,
        hub->flush_pings, hub->flush_ping_cnt,
        dirty, dcnt);
    if (err == CULSE_OK) {
        hub->flush_metric_cnt = 0U;
        hub->flush_ping_cnt = 0U;
        hub->last_flush_ms = culse_now_mono_ms();
    }
    return err;
}

static void handle_agent_binary(culse_hub_t *hub, hub_conn_t *c, const uint8_t *pl, size_t plen) {
    culse_wire_hdr_t hdr;
    if (culse_wire_peek_header(pl, plen, &hdr) != CULSE_OK) return;

    culse_node_live_t *lv = culse_hub_find_live(hub, c->node_id, true);
    if (lv == NULL) return;
    int64_t now = culse_now_utc_sec();
    lv->online = true;
    lv->last_seen_utc = now;
    lv->offline_alerted = false;

    if (hdr.type == CULSE_MSG_HELLO) {
        if (culse_wire_decode_hello(pl, plen, &hdr, &lv->hello) == CULSE_OK) {
            lv->has_hello = true;
            CULSE_LOGI("hub", "HELLO node=%s os=%s arch=%s virt=%s",
                       c->node_id, lv->hello.os_full, lv->hello.arch, lv->hello.virt);
        }
        return;
    }

    if (hdr.type == CULSE_MSG_METRICS) {
        culse_msg_metrics_t m;
        if (culse_wire_decode_metrics(pl, plen, &hdr, &m) != CULSE_OK) return;
        lv->metrics = m;
        lv->has_metrics = true;

        /* Update independent cycle traffic ledger */
        const culse_node_cfg_t *nc = find_node_cfg(hub, c->node_id);
        uint8_t reset_day = nc ? nc->reset_day : 1U;
        culse_ledger_apply_sample(&lv->ledger, now, reset_day,
                                  lv->has_hello ? lv->hello.boot_id : "",
                                  m.iface_hash, m.net_rx_total, m.net_tx_total);
        lv->ledger_dirty = true;

        /* Check cycle traffic threshold alert once per cycle */
        if (nc != NULL && nc->traffic_quota_gb > 0ULL && hub->cfg.traffic_warn_pct > 0U) {
            uint64_t billed = culse_ledger_billed_bytes(&lv->ledger, nc->billing_mode);
            uint64_t quota_b = nc->traffic_quota_gb * 1024ULL * 1024ULL * 1024ULL;
            uint64_t pct = (billed * 100ULL) / quota_b;
            if (pct >= hub->cfg.traffic_warn_pct && lv->ledger.alerted_pct < hub->cfg.traffic_warn_pct) {
                lv->ledger.alerted_pct = hub->cfg.traffic_warn_pct;
                char msg[256];
                (void)snprintf(msg, sizeof(msg),
                               "[culse] Traffic alert: %s reached %llu%% of %llu GiB (%s cycle)",
                               nc->name, (unsigned long long)pct,
                               (unsigned long long)nc->traffic_quota_gb,
                               culse_billing_mode_to_str(nc->billing_mode));
                culse_alert_cfg_t ac = build_alert_cfg(hub);
                culse_alert_dispatch_async(&ac, "traffic_threshold", nc->id, msg);
            }
        }

        /* Buffer sample for 60s batched SQLite flush */
        if (hub->flush_metric_cnt < CULSE_FLUSH_METRICS_CAP) {
            culse_metric_row_t *row = &hub->flush_metrics[hub->flush_metric_cnt++];
            copy_str(row->node_id, sizeof(row->node_id), c->node_id);
            row->ts = now;
            row->m = m;
        }
        if (hub->flush_metric_cnt >= (CULSE_FLUSH_METRICS_CAP * 4U) / 5U) {
            (void)culse_hub_flush_now(hub);
        }
        return;
    }

    if (hdr.type == CULSE_MSG_PING_RESULT) {
        culse_msg_ping_result_t pr;
        if (culse_wire_decode_ping_result(pl, plen, &hdr, &pr) != CULSE_OK) return;
        lv->ping_count = pr.count;
        for (uint8_t i = 0; i < pr.count; i++) {
            lv->pings[i] = pr.items[i];
            if (hub->flush_ping_cnt < CULSE_FLUSH_PINGS_CAP) {
                culse_ping_row_t *prow = &hub->flush_pings[hub->flush_ping_cnt++];
                copy_str(prow->node_id, sizeof(prow->node_id), c->node_id);
                prow->target_id = pr.items[i].target_id;
                prow->ts = now;
                prow->rtt_us = pr.items[i].rtt_us;
                prow->ok = pr.items[i].ok;
            }
        }
    }
}

static bool extract_query_param(const char *query, const char *key, char *out, size_t cap) {
    if (query == NULL || key == NULL || out == NULL || cap == 0U) return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t slen = amp ? (size_t)(amp - p) : strlen(p);
        if (slen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = slen - klen - 1U;
            if (vlen >= cap) vlen = cap - 1U;
            memcpy(out, p + klen + 1U, vlen);
            out[vlen] = '\0';
            return true;
        }
        p = amp ? (amp + 1) : (p + slen);
    }
    return false;
}

static bool req_is_admin(culse_hub_t *hub, const culse_http_req_t *req) {
    char sid[CULSE_SID_HEX_LEN + 8U];
    if (!culse_http_cookie_get(req->headers, req->num_headers, "culse_sid", sid, sizeof(sid))) {
        return false;
    }
    return culse_auth_verify_session(&hub->auth, sid);
}

static void handle_ws_upgrade_agent(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req) {
    char bearer[160];
    char node_id[32];
    if (!culse_http_bearer_token(req->headers, req->num_headers, bearer, sizeof(bearer)) ||
        !culse_auth_verify_node_token(&hub->auth, bearer, node_id, sizeof(node_id))) {
        culse_wipe(bearer, sizeof(bearer));
        send_json_str(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_token\"}");
        return;
    }
    culse_wipe(bearer, sizeof(bearer));

    const char *wskey = NULL;
    size_t wskey_len = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "Sec-WebSocket-Key", &wskey, &wskey_len) ||
        wskey_len == 0U || wskey_len >= 64U) {
        send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_ws_key\"}");
        return;
    }
    char key_z[64];
    memcpy(key_z, wskey, wskey_len);
    key_z[wskey_len] = '\0';

    char accept_key[CULSE_WS_ACCEPT_B64_LEN + 1U];
    if (culse_ws_accept_key(key_z, accept_key, sizeof(accept_key)) != CULSE_OK) {
        send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_ws_key\"}");
        return;
    }

    /* Replace any prior live connection for the same node */
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (&hub->conns[i] != c && hub->conns[i].kind == CONN_WS_AGENT &&
            strcmp(hub->conns[i].node_id, node_id) == 0) {
            conn_close(hub, &hub->conns[i]);
        }
    }

    char upg[256];
    int n = snprintf(upg, sizeof(upg),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n",
                     accept_key);
    if (!conn_queue_tx(hub, c, (const uint8_t *)upg, (size_t)n)) {
        conn_close(hub, c);
        return;
    }

    c->kind = CONN_WS_AGENT;
    copy_str(c->node_id, sizeof(c->node_id), node_id);
    c->last_rx_ms = culse_now_mono_ms();

    culse_node_live_t *lv = culse_hub_find_live(hub, node_id, true);
    if (lv != NULL) {
        lv->online = true;
        lv->last_seen_utc = culse_now_utc_sec();
        lv->offline_alerted = false;
        copy_str(lv->peer_ip, sizeof(lv->peer_ip), c->peer_ip);
    }

    const char *ua = NULL;
    size_t ualen = 0;
    (void)culse_http_header_get(req->headers, req->num_headers, "User-Agent", &ua, &ualen);
    CULSE_LOGI("hub", "agent connected: node=%s ip=%s ua=%.*s",
               node_id, c->peer_ip, (int)(ualen > 64U ? 64U : ualen), ua ? ua : "-");

    /* Send ACK + read-only PING_CONFIG immediately */
    culse_msg_ack_t ack = {
        .status = 0,
        .report_interval_ms = 2000U,
        .ping_keepalive_ms = 25000U,
        .server_utc_sec = culse_now_utc_sec()
    };
    uint8_t wbuf[128];
    size_t wlen = 0;
    if (culse_wire_encode_ack(++hub->wire_seq, &ack, wbuf, sizeof(wbuf), &wlen) == CULSE_OK) {
        (void)conn_send_ws(hub, c, CULSE_WS_OP_BINARY, wbuf, wlen);
    }
    push_ping_config_to_agent(hub, c);
}

static void handle_ws_upgrade_live(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req) {
    bool is_admin = req_is_admin(hub, req);
    if (!is_admin) {
        size_t anon_cnt = 0;
        for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
            if (hub->conns[i].kind == CONN_WS_LIVE && !hub->conns[i].is_admin) anon_cnt++;
        }
        if (anon_cnt >= CULSE_MAX_ANON_WS) {
            send_json_str(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"ws_limit\"}");
            return;
        }
    }

    const char *wskey = NULL;
    size_t wskey_len = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "Sec-WebSocket-Key", &wskey, &wskey_len) ||
        wskey_len == 0U || wskey_len >= 64U) {
        send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_ws_key\"}");
        return;
    }
    char key_z[64];
    memcpy(key_z, wskey, wskey_len);
    key_z[wskey_len] = '\0';

    char accept_key[CULSE_WS_ACCEPT_B64_LEN + 1U];
    if (culse_ws_accept_key(key_z, accept_key, sizeof(accept_key)) != CULSE_OK) {
        send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_ws_key\"}");
        return;
    }

    char upg[256];
    int n = snprintf(upg, sizeof(upg),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n",
                     accept_key);
    if (!conn_queue_tx(hub, c, (const uint8_t *)upg, (size_t)n)) {
        conn_close(hub, c);
        return;
    }

    c->kind = CONN_WS_LIVE;
    c->is_admin = is_admin;
    c->last_rx_ms = culse_now_mono_ms();

    char *snap = culse_proj_state_json(hub, is_admin);
    if (snap != NULL) {
        (void)conn_send_ws(hub, c, CULSE_WS_OP_TEXT, (const uint8_t *)snap, strlen(snap));
        free(snap);
    }
}

static void handle_http_request(culse_hub_t *hub, hub_conn_t *c,
                                const culse_http_req_t *req,
                                const char *body, size_t body_len) {
    /* WebSocket upgrades */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/ws/agent") == 0) {
        handle_ws_upgrade_agent(hub, c, req);
        return;
    }
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/ws/live") == 0) {
        handle_ws_upgrade_live(hub, c, req);
        return;
    }

    bool is_admin = req_is_admin(hub, req);

    /* Public + Role-projected endpoints */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/state") == 0) {
        char *json = culse_proj_state_json(hub, is_admin);
        if (json == NULL) {
            send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
            return;
        }
        send_json_str(hub, c, 200, "OK", "Cache-Control: no-store\r\n", json);
        free(json);
        return;
    }

    if (strcmp(req->method, "GET") == 0 && strncmp(req->path, "/api/nodes/", 11U) == 0) {
        const char *rest = req->path + 11U;
        const char *slash = strchr(rest, '/');
        if (slash != NULL && strcmp(slash, "/history") == 0) {
            size_t idlen = (size_t)(slash - rest);
            if (idlen == 0U || idlen >= 32U) {
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_node_id\"}");
                return;
            }
            char node_id[32];
            memcpy(node_id, rest, idlen);
            node_id[idlen] = '\0';

            char range[16] = "24h";
            (void)extract_query_param(req->query, "range", range, sizeof(range));

            culse_err_t err = CULSE_OK;
            char *json = culse_proj_history_json(hub, node_id, range, is_admin, &err);
            if (json == NULL) {
                int code = (err == CULSE_ERR_AUTH) ? 403 : 404;
                send_json_str(hub, c, code, code == 403 ? "Forbidden" : "Not Found",
                              NULL, "{\"error\":\"forbidden\"}");
                return;
            }
            send_json_str(hub, c, 200, "OK", "Cache-Control: no-store\r\n", json);
            free(json);
            return;
        }
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/login") == 0) {
        yyjson_doc *doc = yyjson_read(body, body_len, 0);
        if (doc == NULL) {
            send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
            return;
        }
        yyjson_val *pw = yyjson_obj_get(yyjson_doc_get_root(doc), "password");
        const char *pw_str = yyjson_get_str(pw);
        char sid[CULSE_SID_HEX_LEN + 1U];
        culse_err_t err = pw_str ? culse_auth_login(&hub->auth, c->peer_ip, pw_str, sid) : CULSE_ERR_INVAL;
        yyjson_doc_free(doc);

        if (err == CULSE_ERR_LIMIT) {
            send_json_str(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"rate_limited\"}");
            return;
        }
        if (err != CULSE_OK) {
            send_json_str(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_password\"}");
            return;
        }
        char cookie_hdr[192];
        (void)snprintf(cookie_hdr, sizeof(cookie_hdr),
                       "Set-Cookie: culse_sid=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=86400\r\n",
                       sid);
        culse_wipe(sid, sizeof(sid));
        send_json_str(hub, c, 200, "OK", cookie_hdr, "{\"ok\":true}");
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/logout") == 0) {
        char sid[CULSE_SID_HEX_LEN + 8U];
        if (culse_http_cookie_get(req->headers, req->num_headers, "culse_sid", sid, sizeof(sid))) {
            culse_auth_logout(&hub->auth, sid);
        }
        send_json_str(hub, c, 200, "OK",
                      "Set-Cookie: culse_sid=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0\r\n",
                      "{\"ok\":true}");
        return;
    }

    /* Admin-only routes */
    if (strncmp(req->path, "/api/admin/", 11U) == 0) {
        if (!is_admin) {
            send_json_str(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"auth_required\"}");
            return;
        }

        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/admin/nodes") == 0) {
            yyjson_doc *doc = yyjson_read(body, body_len, 0);
            if (doc == NULL) {
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
                return;
            }
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *id = yyjson_get_str(yyjson_obj_get(root, "id"));
            const char *name = yyjson_get_str(yyjson_obj_get(root, "name"));
            if (id == NULL || id[0] == '\0' || strlen(id) >= 32U || hub->cfg.node_count >= CULSE_MAX_NODES) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_node\"}");
                return;
            }

            culse_node_cfg_t *nd = find_node_cfg(hub, id);
            bool is_new = (nd == NULL);
            if (is_new) {
                nd = &hub->cfg.nodes[hub->cfg.node_count++];
                memset(nd, 0, sizeof(*nd));
                copy_str(nd->id, sizeof(nd->id), id);
                copy_str(nd->group, sizeof(nd->group), "default");
                nd->reset_day = 1U;
            }
            copy_str(nd->name, sizeof(nd->name), (name && name[0]) ? name : id);
            const char *grp = yyjson_get_str(yyjson_obj_get(root, "group"));
            if (grp) copy_str(nd->group, sizeof(nd->group), grp);
            const char *reg = yyjson_get_str(yyjson_obj_get(root, "region"));
            if (reg) copy_str(nd->region, sizeof(nd->region), reg);
            yyjson_val *hid = yyjson_obj_get(root, "hidden");
            if (yyjson_is_bool(hid)) nd->hidden = yyjson_get_bool(hid);
            const char *bm = yyjson_get_str(yyjson_obj_get(root, "billing_mode"));
            if (bm) {
                if (strcmp(bm, "outbound") == 0) nd->billing_mode = CULSE_BILL_OUTBOUND;
                else if (strcmp(bm, "max") == 0) nd->billing_mode = CULSE_BILL_MAX;
                else nd->billing_mode = CULSE_BILL_BOTH;
            }
            yyjson_val *qgb = yyjson_obj_get(root, "traffic_quota_gb");
            if (yyjson_is_uint(qgb)) nd->traffic_quota_gb = yyjson_get_uint(qgb);
            yyjson_val *rday = yyjson_obj_get(root, "reset_day");
            if (yyjson_is_uint(rday)) {
                uint64_t rv = yyjson_get_uint(rday);
                if (rv >= 1ULL && rv <= 28ULL) nd->reset_day = (uint8_t)rv;
            }
            const char *pr = yyjson_get_str(yyjson_obj_get(root, "price"));
            if (pr) copy_str(nd->price, sizeof(nd->price), pr);
            const char *ex = yyjson_get_str(yyjson_obj_get(root, "expires_at"));
            if (ex) copy_str(nd->expires_at, sizeof(nd->expires_at), ex);
            const char *pubr = yyjson_get_str(yyjson_obj_get(root, "public_remark"));
            if (pubr) copy_str(nd->public_remark, sizeof(nd->public_remark), pubr);
            const char *privr = yyjson_get_str(yyjson_obj_get(root, "private_remark"));
            if (privr) copy_str(nd->private_remark, sizeof(nd->private_remark), privr);

            yyjson_doc_free(doc);
            (void)culse_config_save_atomic(hub->config_path, &hub->cfg);

            char token_plain[128] = "";
            if (is_new) {
                (void)culse_auth_issue_node_token(&hub->auth, nd->id, token_plain, sizeof(token_plain));
            }
            yyjson_mut_doc *odoc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *oroot = yyjson_mut_obj(odoc);
            yyjson_mut_doc_set_root(odoc, oroot);
            yyjson_mut_obj_add_bool(odoc, oroot, "ok", true);
            yyjson_mut_obj_add_str(odoc, oroot, "id", nd->id);
            if (token_plain[0] != '\0') {
                yyjson_mut_obj_add_str(odoc, oroot, "token", token_plain);
            }
            char *out = yyjson_mut_write(odoc, 0, NULL);
            yyjson_mut_doc_free(odoc);
            culse_wipe(token_plain, sizeof(token_plain));
            send_json_str(hub, c, 200, "OK", NULL, out ? out : "{\"ok\":true}");
            free(out);
            return;
        }

        if (strcmp(req->method, "DELETE") == 0 && strncmp(req->path, "/api/admin/nodes/", 17U) == 0) {
            const char *id = req->path + 17U;
            for (size_t i = 0; i < hub->cfg.node_count; i++) {
                if (strcmp(hub->cfg.nodes[i].id, id) == 0) {
                    if (i + 1U < hub->cfg.node_count) {
                        memmove(&hub->cfg.nodes[i], &hub->cfg.nodes[i + 1U],
                                (hub->cfg.node_count - i - 1U) * sizeof(hub->cfg.nodes[0]));
                    }
                    hub->cfg.node_count--;
                    (void)culse_config_save_atomic(hub->config_path, &hub->cfg);
                    (void)culse_auth_revoke_node_token(&hub->auth, id);
                    for (size_t k = 0; k < CULSE_MAX_CONNS; k++) {
                        if (hub->conns[k].kind == CONN_WS_AGENT && strcmp(hub->conns[k].node_id, id) == 0) {
                            conn_close(hub, &hub->conns[k]);
                        }
                    }
                    send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
                    return;
                }
            }
            send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
            return;
        }

        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/admin/settings") == 0) {
            yyjson_doc *doc = yyjson_read(body, body_len, 0);
            if (doc == NULL) {
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
                return;
            }
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *st = yyjson_get_str(yyjson_obj_get(root, "site_title"));
            if (st && st[0]) copy_str(hub->cfg.site_title, sizeof(hub->cfg.site_title), st);
            const char *th = yyjson_get_str(yyjson_obj_get(root, "theme"));
            if (th) {
                if (strcmp(th, "cyan") == 0) hub->cfg.theme = CULSE_THEME_CYAN;
                else if (strcmp(th, "amber") == 0) hub->cfg.theme = CULSE_THEME_AMBER;
                else hub->cfg.theme = CULSE_THEME_GREEN;
            }
            yyjson_val *go = yyjson_obj_get(root, "globe_open");
            if (yyjson_is_bool(go)) hub->cfg.globe_default_open = yyjson_get_bool(go);

            bool geo_changed = false;
            const char *gm = yyjson_get_str(yyjson_obj_get(root, "geoip_mode"));
            if (gm) {
                hub->cfg.geoip_mode = (strcmp(gm, "mmdb") == 0) ? CULSE_GEOIP_MMDB : CULSE_GEOIP_MANUAL;
                geo_changed = true;
            }
            const char *mp = yyjson_get_str(yyjson_obj_get(root, "mmdb_path"));
            if (mp) {
                copy_str(hub->cfg.mmdb_path, sizeof(hub->cfg.mmdb_path), mp);
                geo_changed = true;
            }
            const char *chat = yyjson_get_str(yyjson_obj_get(root, "telegram_chat_id"));
            if (chat) copy_str(hub->cfg.telegram_chat_id, sizeof(hub->cfg.telegram_chat_id), chat);
            const char *wh = yyjson_get_str(yyjson_obj_get(root, "webhook_url"));
            if (wh) copy_str(hub->cfg.webhook_url, sizeof(hub->cfg.webhook_url), wh);
            yyjson_val *og = yyjson_obj_get(root, "offline_grace_sec");
            if (yyjson_is_uint(og)) hub->cfg.offline_grace_sec = (uint32_t)yyjson_get_uint(og);
            yyjson_val *tw = yyjson_obj_get(root, "traffic_warn_pct");
            if (yyjson_is_uint(tw) && yyjson_get_uint(tw) <= 100ULL) hub->cfg.traffic_warn_pct = (uint8_t)yyjson_get_uint(tw);
            yyjson_val *ew = yyjson_obj_get(root, "expiry_warn_days");
            if (yyjson_is_uint(ew)) hub->cfg.expiry_warn_days = (uint16_t)yyjson_get_uint(ew);

            const char *tg_tok = yyjson_get_str(yyjson_obj_get(root, "telegram_bot_token"));
            if (tg_tok) {
                copy_str(hub->auth.telegram_bot_token, sizeof(hub->auth.telegram_bot_token), tg_tok);
                (void)culse_auth_save(&hub->auth);
            }
            const char *new_pw = yyjson_get_str(yyjson_obj_get(root, "new_password"));
            if (new_pw && new_pw[0]) {
                (void)culse_auth_set_password(&hub->auth, new_pw);
            }

            yyjson_doc_free(doc);
            (void)culse_config_save_atomic(hub->config_path, &hub->cfg);
            if (geo_changed) {
                culse_geoip_close(hub->geoip);
                hub->geoip = culse_geoip_open(hub->cfg.geoip_mode, hub->cfg.mmdb_path);
            }
            send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }

        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/admin/pings") == 0) {
            yyjson_doc *doc = yyjson_read(body, body_len, 0);
            if (doc == NULL) {
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
                return;
            }
            yyjson_val *arr = yyjson_obj_get(yyjson_doc_get_root(doc), "targets");
            if (!yyjson_is_arr(arr)) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_targets\"}");
                return;
            }
            hub->cfg.ping_count = 0U;
            size_t idx, max;
            yyjson_val *item;
            yyjson_arr_foreach(arr, idx, max, item) {
                if (hub->cfg.ping_count >= CULSE_MAX_PING_TARGETS) break;
                const char *host = yyjson_get_str(yyjson_obj_get(item, "host"));
                uint64_t port = yyjson_get_uint(yyjson_obj_get(item, "port"));
                if (!host || !host[0] || port == 0ULL || port > 65535ULL) continue;
                culse_ping_cfg_t *p = &hub->cfg.pings[hub->cfg.ping_count++];
                memset(p, 0, sizeof(*p));
                uint64_t tid = yyjson_get_uint(yyjson_obj_get(item, "id"));
                p->id = (uint16_t)(tid ? tid : (hub->cfg.ping_count));
                const char *nm = yyjson_get_str(yyjson_obj_get(item, "name"));
                copy_str(p->name, sizeof(p->name), (nm && nm[0]) ? nm : host);
                copy_str(p->host, sizeof(p->host), host);
                p->port = (uint16_t)port;
                uint64_t iv = yyjson_get_uint(yyjson_obj_get(item, "interval_sec"));
                p->interval_sec = (uint16_t)((iv >= 5ULL && iv <= 3600ULL) ? iv : 30ULL);
                yyjson_val *en = yyjson_obj_get(item, "enabled");
                p->enabled = yyjson_is_bool(en) ? yyjson_get_bool(en) : true;
            }
            yyjson_doc_free(doc);
            (void)culse_config_save_atomic(hub->config_path, &hub->cfg);
            push_ping_config_to_all_agents(hub);
            send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }

        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/admin/alerts/test") == 0) {
            culse_alert_cfg_t ac = build_alert_cfg(hub);
            culse_alert_dispatch_async(&ac, "test", "hub", "[culse] Test alert notification");
            send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }

        if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/admin/backup") == 0) {
            char bpath[128];
            (void)snprintf(bpath, sizeof(bpath), "/tmp/culse-backup-%ld.db", (long)getpid());
            (void)unlink(bpath);
            if (hub->storage == NULL || culse_storage_backup(hub->storage, bpath) != CULSE_OK) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_failed\"}");
                return;
            }
            FILE *fp = fopen(bpath, "rb");
            (void)unlink(bpath);
            if (fp == NULL) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_read\"}");
                return;
            }
            (void)fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            (void)fseek(fp, 0, SEEK_SET);
            if (sz > 0 && (size_t)sz <= CULSE_CONN_TX_CAP - 1024U) {
                uint8_t *buf = malloc((size_t)sz);
                if (buf != NULL && fread(buf, 1U, (size_t)sz, fp) == (size_t)sz) {
                    send_http_resp(hub, c, 200, "OK", "application/octet-stream",
                                   "Content-Disposition: attachment; filename=\"culse-backup.db\"\r\n",
                                   buf, (size_t)sz);
                } else {
                    send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_oom\"}");
                }
                free(buf);
            } else {
                send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true,\"note\":\"backup_generated\"}");
            }
            fclose(fp);
            return;
        }

        send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
        return;
    }

    /* Static embedded assets (SPA fallback to "/" for client-side routes) */
    if (strcmp(req->method, "GET") == 0) {
        const culse_asset_t *asset = culse_asset_find(req->path);
        if (asset == NULL && strncmp(req->path, "/api/", 5U) != 0) {
            asset = culse_asset_find("/");
        }
        if (asset != NULL) {
            const char *extra = asset->gzipped
                ? "Content-Encoding: gzip\r\nCache-Control: public, max-age=300\r\n"
                : "Cache-Control: public, max-age=60\r\n";
            send_http_resp(hub, c, 200, "OK", asset->content_type, extra, asset->data, asset->len);
            return;
        }
    }

    send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
}

static void on_conn_readable(culse_hub_t *hub, hub_conn_t *c) {
    for (;;) {
        if (c->rx_len >= CULSE_CONN_RX_CAP) {
            conn_close(hub, c);
            return;
        }
        ssize_t n = recv(c->fd, c->rx + c->rx_len, CULSE_CONN_RX_CAP - c->rx_len, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            conn_close(hub, c);
            return;
        }
        if (n == 0) {
            conn_close(hub, c);
            return;
        }
        c->rx_len += (size_t)n;
        c->last_rx_ms = culse_now_mono_ms();
    }

    if (c->kind == CONN_HTTP) {
        culse_http_req_t req;
        int pr = culse_http_parse_request((const char *)c->rx, c->rx_len, &req);
        if (pr == 1) return; /* need more */
        if (pr < 0) {
            send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_http\"}");
            return;
        }
        size_t content_len = 0;
        const char *cl_val = NULL;
        size_t cl_len = 0;
        if (culse_http_header_get(req.headers, req.num_headers, "Content-Length", &cl_val, &cl_len)) {
            char clbuf[24];
            if (cl_len >= sizeof(clbuf)) {
                send_json_str(hub, c, 413, "Payload Too Large", NULL, "{\"error\":\"body_limit\"}");
                return;
            }
            memcpy(clbuf, cl_val, cl_len);
            clbuf[cl_len] = '\0';
            content_len = (size_t)strtoull(clbuf, NULL, 10);
            if (content_len > CULSE_HTTP_MAX_BODY) {
                send_json_str(hub, c, 413, "Payload Too Large", NULL, "{\"error\":\"body_limit\"}");
                return;
            }
        }
        if (c->rx_len < req.head_len + content_len) {
            return; /* wait for full body */
        }

        const char *body = (const char *)(c->rx + req.head_len);
        size_t consumed = req.head_len + content_len;
        handle_http_request(hub, c, &req, body, content_len);
        if (c->kind == CONN_UNUSED) return;

        size_t rem = c->rx_len - consumed;
        if (rem > 0U) memmove(c->rx, c->rx + consumed, rem);
        c->rx_len = rem;
    }

    if (c->kind == CONN_WS_AGENT || c->kind == CONN_WS_LIVE) {
        while (c->rx_len > 0U && c->kind != CONN_UNUSED) {
            culse_ws_frame_t wf;
            culse_ws_dec_status_t st = culse_ws_decode_frame(c->rx, c->rx_len, true, &wf);
            if (st == CULSE_WS_DEC_NEED_MORE) break;
            if (st == CULSE_WS_DEC_ERR) {
                conn_close(hub, c);
                return;
            }
            culse_ws_unmask(c->rx + wf.header_len, wf.payload_len, wf.mask_key);
            const uint8_t *pl = c->rx + wf.header_len;

            if (wf.opcode == CULSE_WS_OP_PING) {
                (void)conn_send_ws(hub, c, CULSE_WS_OP_PONG, pl, wf.payload_len);
            } else if (wf.opcode == CULSE_WS_OP_CLOSE) {
                (void)conn_send_ws(hub, c, CULSE_WS_OP_CLOSE, NULL, 0U);
                c->close_after_tx = true;
            } else if (c->kind == CONN_WS_AGENT && wf.opcode == CULSE_WS_OP_BINARY) {
                handle_agent_binary(hub, c, pl, wf.payload_len);
            }

            size_t rem = c->rx_len - wf.frame_len;
            if (rem > 0U) memmove(c->rx, c->rx + wf.frame_len, rem);
            c->rx_len = rem;
        }
    }
}

static void on_conn_writable(culse_hub_t *hub, hub_conn_t *c) {
    while (c->tx_off < c->tx_len) {
        ssize_t n = send(c->fd, c->tx + c->tx_off, c->tx_len - c->tx_off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            conn_close(hub, c);
            return;
        }
        c->tx_off += (size_t)n;
    }
    if (c->tx_off >= c->tx_len) {
        c->tx_off = 0U;
        c->tx_len = 0U;
        if (c->close_after_tx) {
            conn_close(hub, c);
            return;
        }
    }
    conn_update_epoll(hub, c);
}

static void accept_clients(culse_hub_t *hub) {
    for (;;) {
        struct sockaddr_storage ss;
        socklen_t slen = sizeof(ss);
        int fd = accept(hub->listen_fd, (struct sockaddr *)&ss, &slen);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }
        (void)set_nonblock(fd);

        hub_conn_t *slot = NULL;
        for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
            if (hub->conns[i].kind == CONN_UNUSED) {
                slot = &hub->conns[i];
                break;
            }
        }
        if (slot == NULL) {
            close(fd);
            continue;
        }

        slot->rx = malloc(CULSE_CONN_RX_CAP);
        slot->tx = malloc(CULSE_CONN_TX_CAP);
        if (slot->rx == NULL || slot->tx == NULL) {
            free(slot->rx);
            free(slot->tx);
            memset(slot, 0, sizeof(*slot));
            slot->fd = -1;
            close(fd);
            continue;
        }

        slot->fd = fd;
        slot->kind = CONN_HTTP;
        slot->last_rx_ms = culse_now_mono_ms();
        if (ss.ss_family == AF_INET) {
            const struct sockaddr_in *s4 = (const struct sockaddr_in *)&ss;
            (void)inet_ntop(AF_INET, &s4->sin_addr, slot->peer_ip, sizeof(slot->peer_ip));
        } else if (ss.ss_family == AF_INET6) {
            const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)&ss;
            (void)inet_ntop(AF_INET6, &s6->sin6_addr, slot->peer_ip, sizeof(slot->peer_ip));
        }

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = slot;
        if (epoll_ctl(hub->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            conn_close(hub, slot);
        }
    }
}

static void broadcast_live_ws(culse_hub_t *hub) {
    bool has_guest = false, has_admin = false;
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (hub->conns[i].kind == CONN_WS_LIVE) {
            if (hub->conns[i].is_admin) has_admin = true;
            else has_guest = true;
        }
    }
    if (!has_guest && !has_admin) return;

    char *guest_json = has_guest ? culse_proj_state_json(hub, false) : NULL;
    char *admin_json = has_admin ? culse_proj_state_json(hub, true) : NULL;

    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub_conn_t *c = &hub->conns[i];
        if (c->kind != CONN_WS_LIVE) continue;
        const char *msg = c->is_admin ? admin_json : guest_json;
        if (msg != NULL) {
            if (!conn_send_ws(hub, c, CULSE_WS_OP_TEXT, (const uint8_t *)msg, strlen(msg))) {
                conn_close(hub, c);
            }
        }
    }

    free(guest_json);
    free(admin_json);
}

static void periodic_housekeeping(culse_hub_t *hub) {
    uint64_t now_ms = culse_now_mono_ms();
    int64_t now_utc = culse_now_utc_sec();

    if (now_ms - hub->last_broadcast_ms >= 1500ULL) {
        hub->last_broadcast_ms = now_ms;
        broadcast_live_ws(hub);
    }

    if (now_ms - hub->last_flush_ms >= 60000ULL) {
        (void)culse_hub_flush_now(hub);
    }

    if (now_utc - hub->last_rollup_utc >= 3600LL && hub->storage != NULL) {
        hub->last_rollup_utc = now_utc;
        (void)culse_storage_rollup_and_prune(hub->storage, now_utc);
    }

    /* Check offline grace alerts */
    if (hub->cfg.offline_grace_sec > 0U) {
        for (size_t i = 0; i < hub->live_count; i++) {
            culse_node_live_t *lv = &hub->live[i];
            if (!lv->online && lv->disconnected_at > 0LL && !lv->offline_alerted &&
                (now_utc - lv->disconnected_at) >= (int64_t)hub->cfg.offline_grace_sec) {
                lv->offline_alerted = true;
                const culse_node_cfg_t *nc = find_node_cfg(hub, lv->node_id);
                char msg[256];
                (void)snprintf(msg, sizeof(msg), "[culse] Node offline: %s (%s)",
                               nc ? nc->name : lv->node_id, lv->node_id);
                culse_alert_cfg_t ac = build_alert_cfg(hub);
                culse_alert_dispatch_async(&ac, "node_offline", lv->node_id, msg);
            }
        }
    }

    /* Drop stale agents (> 90s silent) or idle HTTP connections (> 15s) */
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub_conn_t *c = &hub->conns[i];
        if (c->kind == CONN_HTTP && (now_ms - c->last_rx_ms) > 15000ULL) {
            conn_close(hub, c);
        } else if (c->kind == CONN_WS_AGENT && (now_ms - c->last_rx_ms) > 90000ULL) {
            conn_close(hub, c);
        }
    }
}

culse_err_t culse_hub_create(const char *config_path, culse_hub_t **out_hub) {
    if (config_path == NULL || out_hub == NULL) return CULSE_ERR_INVAL;
    *out_hub = NULL;

    culse_hub_t *hub = calloc(1U, sizeof(*hub));
    if (hub == NULL) return CULSE_ERR_NOMEM;
    hub->listen_fd = -1;
    hub->epfd = -1;
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) hub->conns[i].fd = -1;

    copy_str(hub->config_path, sizeof(hub->config_path), config_path);
    if (culse_config_load(config_path, &hub->cfg) != CULSE_OK) {
        culse_config_init_defaults(&hub->cfg);
        CULSE_LOGW("hub", "config %s not found; using defaults", config_path);
    }

    culse_auth_init(&hub->auth, hub->cfg.secrets_file);
    char gen_pw[64] = "";
    const char *env_pw = getenv("CULSE_ADMIN_PASSWORD");
    culse_err_t err = culse_auth_load_or_bootstrap(&hub->auth, env_pw, gen_pw, sizeof(gen_pw));
    if (err != CULSE_OK) {
        CULSE_LOGE("hub", "auth bootstrap failed (secrets=%s)", hub->cfg.secrets_file);
        culse_hub_destroy(hub);
        return err;
    }
    if (gen_pw[0] != '\0') {
        CULSE_LOGW("hub", "generated initial admin password (save now): %s", gen_pw);
        culse_wipe(gen_pw, sizeof(gen_pw));
    }

    err = culse_storage_open(hub->cfg.sqlite_path, &hub->storage);
    if (err != CULSE_OK) {
        culse_hub_destroy(hub);
        return err;
    }

    hub->geoip = culse_geoip_open(hub->cfg.geoip_mode, hub->cfg.mmdb_path);
    hub->last_flush_ms = culse_now_mono_ms();
    hub->last_rollup_utc = culse_now_utc_sec();

    /* Preload traffic ledgers for configured nodes */
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        (void)culse_hub_find_live(hub, hub->cfg.nodes[i].id, true);
    }

    *out_hub = hub;
    return CULSE_OK;
}

void culse_hub_destroy(culse_hub_t *hub) {
    if (hub == NULL) return;
    (void)culse_hub_flush_now(hub);
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        conn_close(hub, &hub->conns[i]);
    }
    if (hub->listen_fd >= 0) close(hub->listen_fd);
    if (hub->epfd >= 0) close(hub->epfd);
    culse_geoip_close(hub->geoip);
    culse_storage_close(hub->storage);
    culse_wipe(&hub->auth, sizeof(hub->auth));
    free(hub);
}

culse_err_t culse_hub_listen(culse_hub_t *hub, const char *addr_override, uint16_t port_override) {
    if (hub == NULL) return CULSE_ERR_INVAL;
    const char *addr = (addr_override && addr_override[0]) ? addr_override : hub->cfg.listen_addr;
    uint16_t port = (port_override > 0U || addr_override != NULL) ? port_override : hub->cfg.listen_port;

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return CULSE_ERR_IO;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    if (inet_pton(AF_INET, addr, &sin.sin_addr) != 1) {
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(fd, 64) != 0) {
        close(fd);
        return CULSE_ERR_IO;
    }

    socklen_t slen = sizeof(sin);
    if (getsockname(fd, (struct sockaddr *)&sin, &slen) == 0) {
        hub->bound_port = ntohs(sin.sin_port);
    }

    hub->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (hub->epfd < 0) {
        close(fd);
        return CULSE_ERR_IO;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = NULL; /* sentinel for listen_fd */
    if (epoll_ctl(hub->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        close(hub->epfd);
        hub->epfd = -1;
        close(fd);
        return CULSE_ERR_IO;
    }

    hub->listen_fd = fd;
    CULSE_LOGI("hub", "listening on http://%s:%u", addr, hub->bound_port);
    return CULSE_OK;
}

void culse_hub_run(culse_hub_t *hub, volatile sig_atomic_t *stop_flag) {
    if (hub == NULL || hub->epfd < 0) return;

    struct epoll_event events[32];
    while (stop_flag == NULL || *stop_flag == 0) {
        int n = epoll_wait(hub->epfd, events, 32, 200);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].data.ptr == NULL) {
                accept_clients(hub);
                continue;
            }
            hub_conn_t *c = (hub_conn_t *)events[i].data.ptr;
            if (c->kind == CONN_UNUSED) continue;
            if ((events[i].events & (EPOLLERR | EPOLLHUP)) != 0 && (events[i].events & EPOLLIN) == 0) {
                conn_close(hub, c);
                continue;
            }
            if ((events[i].events & EPOLLIN) != 0) {
                on_conn_readable(hub, c);
            }
            if (c->kind != CONN_UNUSED && (events[i].events & EPOLLOUT) != 0) {
                on_conn_writable(hub, c);
            }
        }
        periodic_housekeeping(hub);
    }
    (void)culse_hub_flush_now(hub);
}
