#include "culse/hub.h"
#include "culse/http.h"
#include "culse/version.h"
#include "culse/ws.h"

#include "yyjson.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CULSE_MMDB_FILE_NAME  "geoip.mmdb"
#define CULSE_HTTP_MAX_BODY   32768U
#define CULSE_CONN_RX_INIT    8192U
#define CULSE_CONN_RX_CAP     (CULSE_MAX_FRAME_BYTES + 2048U)
#define CULSE_CONN_TX_CAP     (CULSE_MAX_LIVE_FRAME_BYTES + 4096U)
#define CULSE_STREAM_CHUNK    (64U * 1024U)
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
    size_t      rx_cap;
    size_t      rx_len;
    uint8_t    *tx;
    size_t      tx_cap;
    size_t      tx_len;
    size_t      tx_off;

    int         stream_fd;   /* >= 0 while streaming a file body (e.g. /api/admin/backup) */
    uint64_t    stream_rem;
} hub_conn_t;

struct culse_hub {
    culse_config_t   cfg;                /* [hub] keys from culse.ini + everything loaded from SQLite */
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
    uint32_t         backup_seq;

    uint64_t         last_broadcast_ms;
    uint64_t         last_flush_ms;
    int64_t          last_rollup_utc;
    uint64_t         last_renew_ms;

    culse_fetch_t   *mmdb_fetch;         /* last admin-requested .mmdb download, if any */
    bool             mmdb_fetch_applied; /* its outcome has been taken over by this thread */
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

static bool v4_is_public(const struct in_addr *a) {
    uint32_t h = ntohl(a->s_addr);
    uint8_t b0 = (uint8_t)(h >> 24U), b1 = (uint8_t)(h >> 16U);
    if (b0 == 0U || b0 == 10U || b0 == 127U || b0 >= 224U) return false;
    if (b0 == 100U && (b1 & 0xC0U) == 64U) return false;   /* CGNAT 100.64/10 */
    if (b0 == 169U && b1 == 254U) return false;
    if (b0 == 172U && (b1 & 0xF0U) == 16U) return false;
    if (b0 == 192U && b1 == 168U) return false;
    if ((h & 0xFFFFFF00U) == 0xC0000200U) return false;    /* 192.0.2/24 documentation */
    return true;
}

static bool v6_is_public(const struct in6_addr *a) {
    if ((a->s6_addr[0] & 0xE0U) != 0x20U) return false;    /* global unicast 2000::/3 only */
    if (a->s6_addr[0] == 0x20U && a->s6_addr[1] == 0x01U &&
        a->s6_addr[2] == 0x0DU && a->s6_addr[3] == 0xB8U) return false; /* 2001:db8::/32 */
    return true;
}

/*
 * Pick the address shown to the admin for each family: a public socket peer wins
 * (it is what the Internet sees); otherwise fall back to what the agent reported,
 * which is the only source when the hub sits behind a reverse proxy.
 */
static void resolve_node_addrs(culse_node_live_t *lv) {
    char peer4[16] = "", peer6[46] = "";
    struct in_addr a4;
    struct in6_addr a6;

    if (inet_pton(AF_INET, lv->peer_ip, &a4) == 1) {
        if (v4_is_public(&a4)) copy_str(peer4, sizeof(peer4), lv->peer_ip);
    } else if (inet_pton(AF_INET6, lv->peer_ip, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            if (v4_is_public(&a4)) (void)inet_ntop(AF_INET, &a4, peer4, sizeof(peer4));
        } else if (v6_is_public(&a6)) {
            copy_str(peer6, sizeof(peer6), lv->peer_ip);
        }
    }

    lv->ip4[0] = '\0';
    lv->ip6[0] = '\0';
    if (peer4[0] != '\0') {
        copy_str(lv->ip4, sizeof(lv->ip4), peer4);
    } else if (lv->has_hello && inet_pton(AF_INET, lv->hello.ipv4, &a4) == 1 &&
               a4.s_addr != htonl(INADDR_ANY) && (ntohl(a4.s_addr) >> 24U) != 127U) {
        (void)inet_ntop(AF_INET, &a4, lv->ip4, sizeof(lv->ip4));
    }
    if (peer6[0] != '\0') {
        copy_str(lv->ip6, sizeof(lv->ip6), peer6);
    } else if (lv->has_hello && inet_pton(AF_INET6, lv->hello.ipv6, &a6) == 1 &&
               !IN6_IS_ADDR_UNSPECIFIED(&a6) && !IN6_IS_ADDR_LOOPBACK(&a6) &&
               !IN6_IS_ADDR_LINKLOCAL(&a6) && !IN6_IS_ADDR_V4MAPPED(&a6)) {
        (void)inet_ntop(AF_INET6, &a6, lv->ip6, sizeof(lv->ip6));
    }
}

static culse_node_cfg_t *find_node_cfg(culse_hub_t *hub, const char *node_id) {
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        if (strcmp(hub->cfg.nodes[i].id, node_id) == 0) {
            return &hub->cfg.nodes[i];
        }
    }
    return NULL;
}

void culse_hub_mmdb_path(const culse_hub_t *hub, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (hub == NULL) return;
    char ddir[sizeof(hub->cfg.sqlite_path)];
    culse_hub_data_dir(hub, ddir, sizeof(ddir));
    int n = snprintf(out, cap, "%s%s" CULSE_MMDB_FILE_NAME, ddir, strcmp(ddir, "/") == 0 ? "" : "/");
    if (n < 0 || (size_t)n >= cap) out[0] = '\0';
}

/*
 * Configuration is written to SQLite first and adopted in memory only when that went through, so
 * what the back office shows is what a restart would load. A build without SQLite has no storage
 * handle and keeps configuration in memory only.
 */
static bool store_node(culse_hub_t *hub, const culse_node_cfg_t *nd, const uint8_t *token_hash) {
    return hub->storage == NULL || culse_storage_node_save(hub->storage, nd, token_hash) == CULSE_OK;
}

static bool store_settings(culse_hub_t *hub) {
    return hub->storage == NULL || culse_storage_settings_save(hub->storage, &hub->cfg) == CULSE_OK;
}

static bool store_pings(culse_hub_t *hub) {
    return hub->storage == NULL || culse_storage_pings_save(hub->storage, &hub->cfg) == CULSE_OK;
}

static bool ip_str_is_public(const char *ip) {
    if (ip == NULL || ip[0] == '\0') return false;
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, ip, &a4) == 1) return v4_is_public(&a4);
    if (inet_pton(AF_INET6, ip, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            return v4_is_public(&a4);
        }
        return v6_is_public(&a6);
    }
    return false;
}

/*
 * A node's region comes from the local .mmdb and nowhere else. Tries public addresses first
 * (IPv4, then IPv6, then socket/proxy peer), falling back across all known addresses so a private
 * VPC IPv4 (e.g. 10.0.0.5 on OCI/AWS) never blocks a public IPv6 lookup. The resolved answer is
 * stored with the node so it persists offline, across restarts, or if the .mmdb is removed.
 */
static void refresh_node_geo(culse_hub_t *hub, const culse_node_live_t *lv) {
    culse_node_cfg_t *nd = find_node_cfg(hub, lv->node_id);
    if (nd == NULL) return;
    const char *raw[3] = { lv->ip4, lv->ip6, lv->peer_ip };
    culse_geo_result_t r;
    bool found = false;
    for (int pass = 0; pass < 2 && !found; pass++) {
        for (size_t i = 0; i < 3U; i++) {
            const char *cand = raw[i];
            if (cand == NULL || cand[0] == '\0') continue;
            bool pub = ip_str_is_public(cand);
            if ((pass == 0 && !pub) || (pass == 1 && pub)) continue;
            if (culse_geoip_lookup_ip(hub->geoip, cand, &r)) {
                found = true;
                break;
            }
        }
    }
    if (!found) return;
    if (strcmp(nd->region, r.region) == 0 && nd->has_coords == r.has_coords &&
        (!r.has_coords || (nd->lat == r.lat && nd->lon == r.lon))) {
        return;
    }
    culse_node_cfg_t next = *nd;
    copy_str(next.region, sizeof(next.region), r.region);
    next.lat = r.lat;
    next.lon = r.lon;
    next.has_coords = r.has_coords;
    if (!store_node(hub, &next, NULL)) return;
    *nd = next;
    CULSE_LOGI("hub", "region resolved: node=%s region=%s", nd->id, nd->region);
}

static void conn_update_epoll(culse_hub_t *hub, hub_conn_t *c) {
    if (hub->epfd < 0 || c->fd < 0) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | ((c->tx_len > c->tx_off || c->stream_fd >= 0) ? EPOLLOUT : 0U);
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
    if (c->stream_fd >= 0) {
        close(c->stream_fd);
    }
    if (c->fd >= 0) {
        if (hub->epfd >= 0) (void)epoll_ctl(hub->epfd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
    }
    free(c->rx);
    free(c->tx);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->stream_fd = -1;
}

static bool conn_ensure_tx(hub_conn_t *c, size_t need) {
    if (need > CULSE_CONN_TX_CAP) return false;
    if (need <= c->tx_cap) return true;
    size_t ncap = c->tx_cap ? c->tx_cap : 16384U;
    while (ncap < need && ncap < CULSE_CONN_TX_CAP) {
        ncap = (ncap > CULSE_CONN_TX_CAP / 2U) ? CULSE_CONN_TX_CAP : (ncap * 2U);
    }
    if (ncap < need) ncap = need;
    uint8_t *nbuf = realloc(c->tx, ncap);
    if (nbuf == NULL) return false;
    c->tx = nbuf;
    c->tx_cap = ncap;
    return true;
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
    if (len > CULSE_CONN_TX_CAP || c->tx_len > CULSE_CONN_TX_CAP - len) {
        return false;
    }
    if (!conn_ensure_tx(c, c->tx_len + len)) {
        return false;
    }
    memcpy(c->tx + c->tx_len, data, len);
    c->tx_len += len;
    conn_update_epoll(hub, c);
    return true;
}

static bool conn_send_ws_ex(culse_hub_t *hub, hub_conn_t *c, uint8_t opcode,
                            const uint8_t *payload, size_t len, size_t max_payload) {
    if (len > max_payload) return false;
    uint8_t *frame = malloc(CULSE_WS_MAX_HDR_BYTES + len);
    if (frame == NULL) return false;
    size_t flen = 0;
    culse_err_t err = culse_ws_encode_frame_ex(opcode, true, false, payload, len, max_payload,
                                               frame, CULSE_WS_MAX_HDR_BYTES + len, &flen);
    bool ok = (err == CULSE_OK) && conn_queue_tx(hub, c, frame, flen);
    free(frame);
    return ok;
}

static bool conn_send_ws(culse_hub_t *hub, hub_conn_t *c, uint8_t opcode,
                         const uint8_t *payload, size_t len) {
    return conn_send_ws_ex(hub, c, opcode, payload, len, CULSE_MAX_FRAME_BYTES);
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

typedef struct {
    size_t              n;
    culse_node_secret_t v[CULSE_MAX_NODES];
} token_list_t;

static void collect_token(const char *node_id, const uint8_t *token_hash, void *ud) {
    token_list_t *l = ud;
    if (l->n >= CULSE_MAX_NODES) return;
    copy_str(l->v[l->n].node_id, sizeof(l->v[l->n].node_id), node_id);
    memcpy(l->v[l->n].token_hash, token_hash, CULSE_HASH_BYTES);
    l->n++;
}

/*
 * Fills the agent verification table from the nodes table, where a node and the hash of its token
 * share a row.
 *
 * A secrets file written by a hub that kept the hashes there still has `node_token.<id>` lines.
 * Each is moved into its node's row; a token whose node has no row gets one, named after its id
 * and hidden, so its agent keeps reporting with the token it has and nothing becomes public that
 * the admin did not publish. Once every line is in the database the file is rewritten without them.
 */
static void load_node_tokens(culse_hub_t *hub) {
    culse_auth_t *auth = &hub->auth;
    token_list_t *stored = calloc(1U, sizeof(*stored));
    if (stored == NULL) return;
    if (hub->storage != NULL) (void)culse_storage_node_tokens_each(hub->storage, collect_token, stored);

    if (auth->node_tokens_in_file) {
        size_t moved = 0, added = 0, failed = 0;
        for (size_t i = 0; i < auth->node_secret_count; i++) {
            const culse_node_secret_t *s = &auth->node_secrets[i];
            bool have = false;
            for (size_t k = 0; k < stored->n; k++) {
                if (strcmp(stored->v[k].node_id, s->node_id) == 0) { have = true; break; }
            }
            if (have) continue; /* the row already has a token: that one counts */

            const culse_node_cfg_t *cur = find_node_cfg(hub, s->node_id);
            culse_node_cfg_t nd;
            if (cur != NULL) {
                nd = *cur;
            } else {
                if (hub->cfg.node_count >= CULSE_MAX_NODES) { failed++; continue; }
                culse_node_cfg_init(&nd, s->node_id);
                nd.hidden = true;
            }
            if (!store_node(hub, &nd, s->token_hash)) { failed++; continue; }
            if (cur == NULL) {
                hub->cfg.nodes[hub->cfg.node_count++] = nd;
                added++;
            }
            moved++;
        }
        if (hub->storage != NULL && failed == 0U) {
            auth->node_tokens_in_file = false;
            if (culse_auth_save(auth) == CULSE_OK) {
                CULSE_LOGI("hub", "moved %zu node token(s) from %s into the database; %zu node(s) without "
                                  "a row were added as hidden", moved, auth->secrets_path, added);
            } else {
                auth->node_tokens_in_file = true;
                CULSE_LOGW("hub", "node tokens are in the database, but %s could not be rewritten without them",
                           auth->secrets_path);
            }
        } else if (failed > 0U) {
            CULSE_LOGW("hub", "%zu node token(s) could not be moved from %s into the database; they stay "
                              "valid and the move is tried again at the next start", failed, auth->secrets_path);
        }
    }

    for (size_t k = 0; k < stored->n; k++) {
        (void)culse_auth_set_node_token(auth, stored->v[k].node_id, stored->v[k].token_hash);
    }
    free(stored);
}

static bool ping_target_known(const culse_hub_t *hub, uint16_t target_id) {
    for (size_t i = 0; i < hub->cfg.ping_count; i++) {
        if (hub->cfg.pings[i].id == target_id) return true;
    }
    return false;
}

static void prune_live_pings(const culse_hub_t *hub, culse_node_live_t *lv) {
    uint8_t keep = 0U;
    for (uint8_t i = 0; i < lv->ping_count && i < CULSE_MAX_PING_TARGETS; i++) {
        if (ping_target_known(hub, lv->pings[i].target_id)) lv->pings[keep++] = lv->pings[i];
    }
    lv->ping_count = keep;
}

/* Samples waiting for the next batch and live node state must drop any target that is gone */
static void forget_unknown_ping_samples(culse_hub_t *hub) {
    size_t keep = 0;
    for (size_t i = 0; i < hub->flush_ping_cnt; i++) {
        if (ping_target_known(hub, hub->flush_pings[i].target_id)) hub->flush_pings[keep++] = hub->flush_pings[i];
    }
    hub->flush_ping_cnt = keep;
    for (size_t i = 0; i < hub->live_count; i++) {
        prune_live_pings(hub, &hub->live[i]);
    }
}

/*
 * The database rows of a deleted node are already gone. This drops what the hub still holds for
 * it in memory: its live state with the traffic ledger, and the samples waiting for the next
 * batch, which would otherwise write the ledger and the history back.
 */
static void forget_node(culse_hub_t *hub, const char *node_id) {
    for (size_t i = 0; i < hub->live_count; i++) {
        if (strcmp(hub->live[i].node_id, node_id) != 0) continue;
        if (i + 1U < hub->live_count) {
            memmove(&hub->live[i], &hub->live[i + 1U], (hub->live_count - i - 1U) * sizeof(hub->live[0]));
        }
        hub->live_count--;
        break;
    }
    size_t keep = 0;
    for (size_t i = 0; i < hub->flush_metric_cnt; i++) {
        if (strcmp(hub->flush_metrics[i].node_id, node_id) != 0) hub->flush_metrics[keep++] = hub->flush_metrics[i];
    }
    hub->flush_metric_cnt = keep;
    keep = 0;
    for (size_t i = 0; i < hub->flush_ping_cnt; i++) {
        if (strcmp(hub->flush_pings[i].node_id, node_id) != 0) hub->flush_pings[keep++] = hub->flush_pings[i];
    }
    hub->flush_ping_cnt = keep;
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
            resolve_node_addrs(lv);
            refresh_node_geo(hub, lv); /* behind a reverse proxy the agent's own report is the only address */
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
        prune_live_pings(hub, lv);
        for (uint8_t i = 0; i < pr.count && i < CULSE_MAX_PING_TARGETS; i++) {
            /* An agent may still report a target that was removed a moment ago; ignore it */
            if (!ping_target_known(hub, pr.items[i].target_id)) continue;
            bool updated = false;
            for (uint8_t j = 0; j < lv->ping_count && j < CULSE_MAX_PING_TARGETS; j++) {
                if (lv->pings[j].target_id == pr.items[i].target_id) {
                    lv->pings[j] = pr.items[i];
                    updated = true;
                    break;
                }
            }
            if (!updated && lv->ping_count < CULSE_MAX_PING_TARGETS) {
                lv->pings[lv->ping_count++] = pr.items[i];
            }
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

void culse_hub_data_dir(const culse_hub_t *hub, char *out, size_t cap) {
    if (out == NULL || cap == 0U) return;
    out[0] = '\0';
    if (hub == NULL) return;
    const char *p = hub->cfg.sqlite_path;
    const char *slash = strrchr(p, '/');
    if (slash == NULL) {
        copy_str(out, cap, ".");
    } else if (slash == p) {
        copy_str(out, cap, "/");
    } else {
        size_t n = (size_t)(slash - p);
        if (n >= cap) n = cap - 1U;
        memcpy(out, p, n);
        out[n] = '\0';
    }
}

void culse_hub_mmdb_dl_status(culse_hub_t *hub, culse_fetch_status_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (hub == NULL || hub->mmdb_fetch == NULL) return;
    culse_fetch_status(hub->mmdb_fetch, out);
    /* Not "done" until this thread has switched GeoIP over to the new file */
    if (out->state == CULSE_FETCH_DONE && !hub->mmdb_fetch_applied) out->state = CULSE_FETCH_RUNNING;
}

/*
 * Runs on the epoll thread only. The worker just leaves a verified file behind at the fixed path;
 * remembering the link, reopening the GeoIP reader and re-resolving the nodes happens here.
 */
static void poll_mmdb_download(culse_hub_t *hub) {
    if (hub->mmdb_fetch == NULL || hub->mmdb_fetch_applied) return;
    culse_fetch_status_t st;
    culse_fetch_status(hub->mmdb_fetch, &st);
    if (st.state == CULSE_FETCH_RUNNING) return;
    hub->mmdb_fetch_applied = true;
    if (st.state != CULSE_FETCH_DONE) return;

    copy_str(hub->cfg.mmdb_url, sizeof(hub->cfg.mmdb_url), culse_fetch_url(hub->mmdb_fetch));
    if (!store_settings(hub)) CULSE_LOGE("hub", "mmdb link not saved; it is kept until the next restart");
    culse_geoip_close(hub->geoip);
    hub->geoip = culse_geoip_open(culse_fetch_dest(hub->mmdb_fetch));
    CULSE_LOGI("hub", "mmdb downloaded: %s (%llu bytes)", culse_fetch_dest(hub->mmdb_fetch),
               (unsigned long long)st.received);
    for (size_t i = 0; i < hub->live_count; i++) refresh_node_geo(hub, &hub->live[i]);
}

size_t culse_hub_auto_renew(culse_hub_t *hub, const char *today) {
    if (hub == NULL || today == NULL) return 0U;
    size_t changed = 0;
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        culse_node_cfg_t *nd = &hub->cfg.nodes[i];
        if (!nd->auto_renew || nd->expires_at[0] == '\0' || nd->bill_cycle == CULSE_CYCLE_ONCE) continue;
        /* A node that is still reporting is evidently still paid for; a silent one keeps its date */
        const culse_node_live_t *lv = culse_hub_find_live(hub, nd->id, false);
        if (lv == NULL || !lv->online) continue;
        char next[11];
        if (!culse_bill_next_expiry(nd->expires_at, nd->bill_cycle, today, next)) continue;
        culse_node_cfg_t renewed = *nd;
        copy_str(renewed.expires_at, sizeof(renewed.expires_at), next);
        if (!store_node(hub, &renewed, NULL)) continue; /* still due, so the next tick tries again */
        CULSE_LOGI("hub", "auto-renew: node=%s expires_at %s -> %s", nd->id, nd->expires_at, next);
        *nd = renewed;
        changed++;
    }
    return changed;
}

size_t culse_hub_check_expiry_alerts(culse_hub_t *hub, const char *today) {
    if (hub == NULL || today == NULL || hub->cfg.expiry_warn_days == 0U) return 0U;
    size_t sent = 0U;
    int warn_days = (int)hub->cfg.expiry_warn_days;
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        const culse_node_cfg_t *nd = &hub->cfg.nodes[i];
        if (nd->expires_at[0] == '\0') continue;
        int days = 0;
        if (!culse_ymd_days_until(nd->expires_at, today, &days)) continue;
        if (days < 0 || days > warn_days) continue;
        culse_node_live_t *lv = culse_hub_find_live(hub, nd->id, true);
        if (lv == NULL || strcmp(lv->expiry_alerted_date, nd->expires_at) == 0) continue;
        copy_str(lv->expiry_alerted_date, sizeof(lv->expiry_alerted_date), nd->expires_at);
        char msg[256];
        if (days == 0) {
            (void)snprintf(msg, sizeof(msg), "[culse] Expiry reminder: %s (%s) expires today (%s)",
                           nd->name, nd->id, nd->expires_at);
        } else {
            (void)snprintf(msg, sizeof(msg), "[culse] Expiry reminder: %s (%s) expires on %s (in %d day%s)",
                           nd->name, nd->id, nd->expires_at, days, days == 1 ? "" : "s");
        }
        culse_alert_cfg_t ac = build_alert_cfg(hub);
        culse_alert_dispatch_async(&ac, "node_expiry", nd->id, msg);
        sent++;
    }
    return sent;
}

static bool peer_is_loopback(const char *ip) {
    if (ip == NULL || ip[0] == '\0') return false;
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, ip, &a4) == 1) {
        return (ntohl(a4.s_addr) >> 24U) == 127U;
    }
    if (inet_pton(AF_INET6, ip, &a6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&a6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            return (ntohl(a4.s_addr) >> 24U) == 127U;
        }
    }
    return false;
}

static bool parse_ip_slice(const char *p, size_t len, char *out, size_t cap) {
    while (len > 0U && (*p == ' ' || *p == '\t')) { p++; len--; }
    while (len > 0U && (p[len - 1U] == ' ' || p[len - 1U] == '\t')) len--;
    if (len == 0U || len >= cap || len >= 64U) return false;
    char tmp[64];
    memcpy(tmp, p, len);
    tmp[len] = '\0';
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, tmp, &a4) == 1) {
        return inet_ntop(AF_INET, &a4, out, (socklen_t)cap) != NULL;
    }
    if (inet_pton(AF_INET6, tmp, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            return inet_ntop(AF_INET, &a4, out, (socklen_t)cap) != NULL;
        }
        return inet_ntop(AF_INET6, &a6, out, (socklen_t)cap) != NULL;
    }
    return false;
}

/*
 * Resolve real client IP when sitting behind a local reverse proxy (loopback socket peer only).
 * Prefers X-Real-IP, then the rightmost entry of X-Forwarded-For (appended by the trusted proxy).
 */
static void req_client_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap) {
    copy_str(out, cap, c->peer_ip);
    if (!peer_is_loopback(c->peer_ip)) return;

    const char *v = NULL;
    size_t vl = 0;
    if (culse_http_header_get(req->headers, req->num_headers, "X-Real-IP", &v, &vl)) {
        if (parse_ip_slice(v, vl, out, cap)) return;
    }
    if (culse_http_header_get(req->headers, req->num_headers, "X-Forwarded-For", &v, &vl)) {
        const char *end = v + vl;
        while (end > v && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == ',')) end--;
        const char *start = end;
        while (start > v && start[-1] != ',') start--;
        (void)parse_ip_slice(start, (size_t)(end - start), out, cap);
    }
}

/*
 * Same as req_client_ip, for Bearer-authenticated agent endpoints (/ws/agent and /api/agent/ip):
 * also checks CF-Connecting-IP when behind a loopback proxy so agents behind Cloudflare report
 * their true egress IP even when the local proxy did not rewrite X-Real-IP from Cloudflare ranges.
 */
static void req_agent_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap) {
    if (peer_is_loopback(c->peer_ip)) {
        const char *v = NULL;
        size_t vl = 0;
        if (culse_http_header_get(req->headers, req->num_headers, "CF-Connecting-IP", &v, &vl) &&
            parse_ip_slice(v, vl, out, cap)) {
            return;
        }
    }
    req_client_ip(c, req, out, cap);
}

static bool req_is_https(const hub_conn_t *c, const culse_http_req_t *req) {
    if (!peer_is_loopback(c->peer_ip)) return false;
    const char *v = NULL;
    size_t vl = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "X-Forwarded-Proto", &v, &vl)) {
        return false;
    }
    return vl == 5U &&
           tolower((unsigned char)v[0]) == 'h' && tolower((unsigned char)v[1]) == 't' &&
           tolower((unsigned char)v[2]) == 't' && tolower((unsigned char)v[3]) == 'p' &&
           tolower((unsigned char)v[4]) == 's';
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

    char client_ip[64];
    req_agent_ip(c, req, client_ip, sizeof(client_ip));

    culse_node_live_t *lv = culse_hub_find_live(hub, node_id, true);
    if (lv != NULL) {
        lv->online = true;
        lv->last_seen_utc = culse_now_utc_sec();
        lv->offline_alerted = false;
        copy_str(lv->peer_ip, sizeof(lv->peer_ip), client_ip);
        resolve_node_addrs(lv);
        refresh_node_geo(hub, lv);
    }

    const char *ua = NULL;
    size_t ualen = 0;
    (void)culse_http_header_get(req->headers, req->num_headers, "User-Agent", &ua, &ualen);
    CULSE_LOGI("hub", "agent connected: node=%s ip=%s ua=%.*s",
               node_id, client_ip, (int)(ualen > 64U ? 64U : ualen), ua ? ua : "-");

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
        (void)conn_send_ws_ex(hub, c, CULSE_WS_OP_TEXT, (const uint8_t *)snap, strlen(snap),
                              CULSE_MAX_LIVE_FRAME_BYTES);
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

    /* Authenticated agent egress-IP echo (used by NAT IPv4 agents over forced AF_INET) */
    if (strcmp(req->method, "GET") == 0 && strcmp(req->path, "/api/agent/ip") == 0) {
        char bearer[160];
        char node_id[32];
        bool ok = culse_http_bearer_token(req->headers, req->num_headers, bearer, sizeof(bearer)) &&
                  culse_auth_verify_node_token(&hub->auth, bearer, node_id, sizeof(node_id));
        culse_wipe(bearer, sizeof(bearer));
        if (!ok) {
            send_json_str(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_token\"}");
            return;
        }
        char client_ip[64];
        req_agent_ip(c, req, client_ip, sizeof(client_ip));
        char out[96];
        (void)snprintf(out, sizeof(out), "{\"ip\":\"%s\"}", client_ip);
        send_json_str(hub, c, 200, "OK", "Cache-Control: no-store\r\n", out);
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
                if (err == CULSE_ERR_INVAL) {
                    send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_range\"}");
                } else if (err == CULSE_ERR_AUTH) {
                    send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
                } else {
                    send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
                }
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
        yyjson_val *lroot = yyjson_doc_get_root(doc);
        const char *user_str = yyjson_get_str(yyjson_obj_get(lroot, "username"));
        const char *pw_str = yyjson_get_str(yyjson_obj_get(lroot, "password"));
        char sid[CULSE_SID_HEX_LEN + 1U];
        char client_ip[64];
        req_client_ip(c, req, client_ip, sizeof(client_ip));
        /* A missing field is one more wrong credential: same answer, same rate limit */
        culse_err_t err = culse_auth_login(&hub->auth, client_ip, user_str ? user_str : "",
                                           pw_str ? pw_str : "", sid);
        yyjson_doc_free(doc);

        if (err == CULSE_ERR_LIMIT) {
            send_json_str(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"rate_limited\"}");
            return;
        }
        if (err != CULSE_OK) {
            send_json_str(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_credentials\"}");
            return;
        }
        char cookie_hdr[224];
        const char *sec = req_is_https(c, req) ? "; Secure" : "";
        (void)snprintf(cookie_hdr, sizeof(cookie_hdr),
                       "Set-Cookie: culse_sid=%s; HttpOnly; SameSite=Strict%s; Path=/; Max-Age=86400\r\n",
                       sid, sec);
        culse_wipe(sid, sizeof(sid));
        send_json_str(hub, c, 200, "OK", cookie_hdr, "{\"ok\":true}");
        return;
    }

    if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/logout") == 0) {
        char sid[CULSE_SID_HEX_LEN + 8U];
        if (culse_http_cookie_get(req->headers, req->num_headers, "culse_sid", sid, sizeof(sid))) {
            culse_auth_logout(&hub->auth, sid);
        }
        char cookie_hdr[160];
        const char *sec = req_is_https(c, req) ? "; Secure" : "";
        (void)snprintf(cookie_hdr, sizeof(cookie_hdr),
                       "Set-Cookie: culse_sid=; HttpOnly; SameSite=Strict%s; Path=/; Max-Age=0\r\n",
                       sec);
        send_json_str(hub, c, 200, "OK", cookie_hdr, "{\"ok\":true}");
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
            culse_node_cfg_t *cur = (id != NULL) ? find_node_cfg(hub, id) : NULL;
            bool is_new = (cur == NULL);
            if (id == NULL || id[0] == '\0' || strlen(id) >= 32U ||
                (is_new && hub->cfg.node_count >= CULSE_MAX_NODES)) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_node\"}");
                return;
            }
            /* Checked before anything is applied, so a rejected request changes nothing */
            yyjson_val *prio = yyjson_obj_get(root, "priority");
            if (prio != NULL && !yyjson_is_int(prio)) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_priority\"}");
                return;
            }

            /* Built on a copy: the node changes in memory only once the database has it */
            culse_node_cfg_t nd;
            if (is_new) culse_node_cfg_init(&nd, id);
            else nd = *cur;
            copy_str(nd.name, sizeof(nd.name), (name && name[0]) ? name : id);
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
            yyjson_val *qgb = yyjson_obj_get(root, "traffic_quota_gb");
            if (yyjson_is_uint(qgb)) nd.traffic_quota_gb = yyjson_get_uint(qgb);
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
            if (ex) copy_str(nd.expires_at, sizeof(nd.expires_at), ex);
            yyjson_val *arn = yyjson_obj_get(root, "auto_renew");
            if (yyjson_is_bool(arn)) nd.auto_renew = yyjson_get_bool(arn);
            const char *pubr = yyjson_get_str(yyjson_obj_get(root, "public_remark"));
            if (pubr) copy_str(nd.public_remark, sizeof(nd.public_remark), pubr);
            const char *privr = yyjson_get_str(yyjson_obj_get(root, "private_remark"));
            if (privr) copy_str(nd.private_remark, sizeof(nd.private_remark), privr);
            yyjson_doc_free(doc);

            /*
             * A new node and the hash of its token are one row written in one transaction, so a
             * node never exists without a token or a token without a node.
             */
            char token_plain[128] = "";
            uint8_t token_hash[CULSE_HASH_BYTES];
            if (is_new && (hub->auth.node_secret_count >= CULSE_MAX_NODES ||
                           culse_auth_new_node_token(token_plain, sizeof(token_plain), token_hash) != CULSE_OK)) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"token_failed\"}");
                return;
            }
            if (!store_node(hub, &nd, is_new ? token_hash : NULL)) {
                culse_wipe(token_plain, sizeof(token_plain));
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                return;
            }
            if (is_new) {
                cur = &hub->cfg.nodes[hub->cfg.node_count++];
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
            send_json_str(hub, c, 200, "OK", NULL, out ? out : "{\"ok\":true}");
            free(out);
            return;
        }

        /* POST /api/admin/nodes/<id>/traffic — correct this cycle's and/or the lifetime rx/tx counters */
        size_t plen_path = strlen(req->path);
        if (strcmp(req->method, "POST") == 0 && strncmp(req->path, "/api/admin/nodes/", 17U) == 0 &&
            plen_path > 17U + 8U && strcmp(req->path + plen_path - 8U, "/traffic") == 0) {
            char nid[32];
            size_t idlen = plen_path - 17U - 8U;
            if (idlen >= sizeof(nid)) {
                send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
                return;
            }
            memcpy(nid, req->path + 17U, idlen);
            nid[idlen] = '\0';
            const culse_node_cfg_t *nc = find_node_cfg(hub, nid);
            if (nc == NULL) {
                send_json_str(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
                return;
            }
            yyjson_doc *doc = yyjson_read(body, body_len, 0);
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
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_traffic\"}");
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
            send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }

        if (strcmp(req->method, "DELETE") == 0 && strncmp(req->path, "/api/admin/nodes/", 17U) == 0) {
            const char *id = req->path + 17U;
            for (size_t i = 0; i < hub->cfg.node_count; i++) {
                if (strcmp(hub->cfg.nodes[i].id, id) == 0) {
                    if (hub->storage != NULL && culse_storage_node_delete(hub->storage, id) != CULSE_OK) {
                        send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                        return;
                    }
                    if (i + 1U < hub->cfg.node_count) {
                        memmove(&hub->cfg.nodes[i], &hub->cfg.nodes[i + 1U],
                                (hub->cfg.node_count - i - 1U) * sizeof(hub->cfg.nodes[0]));
                    }
                    hub->cfg.node_count--;
                    (void)culse_auth_revoke_node_token(&hub->auth, id);
                    for (size_t k = 0; k < CULSE_MAX_CONNS; k++) {
                        if (hub->conns[k].kind == CONN_WS_AGENT && strcmp(hub->conns[k].node_id, id) == 0) {
                            conn_close(hub, &hub->conns[k]);
                        }
                    }
                    forget_node(hub, id);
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
            /* Checked before anything is applied, so a rejected request changes nothing */
            yyjson_val *auv = yyjson_obj_get(root, "admin_username");
            const char *new_user = yyjson_get_str(auv);
            if (auv != NULL && !culse_auth_username_valid(new_user)) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"invalid_username\"}");
                return;
            }
            culse_config_t *prev = malloc(sizeof(*prev));
            if (prev == NULL) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
                return;
            }
            *prev = hub->cfg;

            const char *st = yyjson_get_str(yyjson_obj_get(root, "site_title"));
            if (st && st[0]) copy_str(hub->cfg.site_title, sizeof(hub->cfg.site_title), st);
            const char *th = yyjson_get_str(yyjson_obj_get(root, "theme"));
            if (th) hub->cfg.theme = culse_theme_from_str(th);
            yyjson_val *go = yyjson_obj_get(root, "globe_open");
            if (yyjson_is_bool(go)) hub->cfg.globe_default_open = yyjson_get_bool(go);
            /* GeoIP has nothing to set here: one fixed file, replaced through /api/admin/geoip/download */
            const char *chat = yyjson_get_str(yyjson_obj_get(root, "telegram_chat_id"));
            if (chat) copy_str(hub->cfg.telegram_chat_id, sizeof(hub->cfg.telegram_chat_id), chat);
            const char *wh = yyjson_get_str(yyjson_obj_get(root, "webhook_url"));
            if (wh) copy_str(hub->cfg.webhook_url, sizeof(hub->cfg.webhook_url), wh);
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

            if (!store_settings(hub)) {
                hub->cfg = *prev;
                free(prev);
                yyjson_doc_free(doc);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                return;
            }
            free(prev);

            /* Credentials stay in the 0600 secrets file, never in the database */
            const char *tg_tok = yyjson_get_str(yyjson_obj_get(root, "telegram_bot_token"));
            const char *wh_sec = yyjson_get_str(yyjson_obj_get(root, "webhook_secret"));
            const char *new_pw = yyjson_get_str(yyjson_obj_get(root, "new_password"));
            bool auth_ok = true;

            if (tg_tok != NULL || wh_sec != NULL) {
                char prev_tg[sizeof(hub->auth.telegram_bot_token)];
                char prev_wh[sizeof(hub->auth.webhook_secret)];
                memcpy(prev_tg, hub->auth.telegram_bot_token, sizeof(prev_tg));
                memcpy(prev_wh, hub->auth.webhook_secret, sizeof(prev_wh));
                if (tg_tok != NULL) copy_str(hub->auth.telegram_bot_token, sizeof(hub->auth.telegram_bot_token), tg_tok);
                if (wh_sec != NULL) copy_str(hub->auth.webhook_secret, sizeof(hub->auth.webhook_secret), wh_sec);
                if (culse_auth_save(&hub->auth) != CULSE_OK) {
                    memcpy(hub->auth.telegram_bot_token, prev_tg, sizeof(prev_tg));
                    memcpy(hub->auth.webhook_secret, prev_wh, sizeof(prev_wh));
                    auth_ok = false;
                }
                culse_wipe(prev_tg, sizeof(prev_tg));
                culse_wipe(prev_wh, sizeof(prev_wh));
            }
            if (auth_ok && new_user != NULL && strcmp(new_user, hub->auth.admin_user) != 0) {
                if (culse_auth_set_username(&hub->auth, new_user) == CULSE_OK) {
                    CULSE_LOGI("hub", "admin username changed");
                } else {
                    auth_ok = false;
                }
            }
            if (auth_ok && new_pw != NULL && new_pw[0] != '\0') {
                if (culse_auth_set_password(&hub->auth, new_pw) != CULSE_OK) {
                    auth_ok = false;
                }
            }

            yyjson_doc_free(doc);
            if (!auth_ok) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                return;
            }
            send_json_str(hub, c, 200, "OK", NULL, "{\"ok\":true}");
            return;
        }

        /* POST /api/admin/geoip/download — fetch a .mmdb from a direct link into the data directory */
        if (strcmp(req->method, "POST") == 0 && strcmp(req->path, "/api/admin/geoip/download") == 0) {
            yyjson_doc *doc = yyjson_read(body, body_len, 0);
            if (doc == NULL) {
                send_json_str(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
                return;
            }
            const char *url = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "url"));
            culse_err_t uerr = culse_fetch_url_check(url);
            if (uerr != CULSE_OK) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 400, "Bad Request", NULL,
                              uerr == CULSE_ERR_UNSUPPORTED ? "{\"error\":\"https_unsupported\"}"
                                                            : "{\"error\":\"invalid_url\"}");
                return;
            }
            poll_mmdb_download(hub); /* settle a transfer that finished since the last tick */
            if (hub->mmdb_fetch != NULL && !hub->mmdb_fetch_applied) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 409, "Conflict", NULL, "{\"error\":\"download_running\"}");
                return;
            }
            char dest[sizeof(hub->cfg.sqlite_path) + 16U];
            culse_hub_mmdb_path(hub, dest, sizeof(dest));
            culse_fetch_t *job = NULL;
            culse_err_t serr = (dest[0] != '\0') ? culse_fetch_start(url, dest, &job) : CULSE_ERR_LIMIT;
            yyjson_doc_free(doc);
            if (serr != CULSE_OK) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"download_start_failed\"}");
                return;
            }
            culse_fetch_release(hub->mmdb_fetch);
            hub->mmdb_fetch = job;
            hub->mmdb_fetch_applied = false;
            CULSE_LOGI("hub", "mmdb download started -> %s", dest);
            send_json_str(hub, c, 202, "Accepted", NULL, "{\"ok\":true}");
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
            culse_config_t *prev = malloc(sizeof(*prev));
            if (prev == NULL) {
                yyjson_doc_free(doc);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
                return;
            }
            *prev = hub->cfg;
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
                copy_str(p->name, sizeof(p->name), (nm && nm[0]) ? nm : host);
                copy_str(p->host, sizeof(p->host), host);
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
                    for (size_t k = 0; !taken && k < prev->ping_count; k++) {
                        if (prev->pings[k].id == cand) taken = true;
                    }
                    if (!taken) { hub->cfg.pings[i].id = cand; break; }
                }
            }
            if (!store_pings(hub)) {
                hub->cfg = *prev;
                free(prev);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"save_failed\"}");
                return;
            }
            free(prev);
            forget_unknown_ping_samples(hub);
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
            if (hub->storage == NULL || culse_storage_backup(hub->storage, bpath) != CULSE_OK) {
                (void)unlink(bpath);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_failed\"}");
                return;
            }
            int bfd = open(bpath, O_RDONLY | O_CLOEXEC);
            (void)unlink(bpath);
            if (bfd < 0) {
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_read\"}");
                return;
            }
            struct stat sb;
            if (fstat(bfd, &sb) != 0 || sb.st_size < 0) {
                close(bfd);
                send_json_str(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"backup_read\"}");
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
            if (hn <= 0 || (size_t)hn >= sizeof(hdr) ||
                !conn_queue_tx(hub, c, (const uint8_t *)hdr, (size_t)hn)) {
                close(bfd);
                conn_close(hub, c);
                return;
            }
            if (total_len > 0ULL) {
                c->stream_fd = bfd;
                c->stream_rem = total_len;
            } else {
                close(bfd);
            }
            c->close_after_tx = true;
            conn_update_epoll(hub, c);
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
        if (c->rx_len >= c->rx_cap) {
            if (c->rx_cap >= CULSE_CONN_RX_CAP) {
                conn_close(hub, c);
                return;
            }
            size_t ncap = c->rx_cap ? (c->rx_cap * 2U) : CULSE_CONN_RX_INIT;
            if (ncap > CULSE_CONN_RX_CAP) ncap = CULSE_CONN_RX_CAP;
            uint8_t *nbuf = realloc(c->rx, ncap);
            if (nbuf == NULL) {
                conn_close(hub, c);
                return;
            }
            c->rx = nbuf;
            c->rx_cap = ncap;
        }
        ssize_t n = recv(c->fd, c->rx + c->rx_len, c->rx_cap - c->rx_len, 0);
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
    for (;;) {
        while (c->tx_off < c->tx_len) {
            ssize_t n = send(c->fd, c->tx + c->tx_off, c->tx_len - c->tx_off, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    conn_update_epoll(hub, c);
                    return;
                }
                if (errno == EINTR) continue;
                conn_close(hub, c);
                return;
            }
            c->tx_off += (size_t)n;
            c->last_rx_ms = culse_now_mono_ms();
        }
        c->tx_off = 0U;
        c->tx_len = 0U;

        if (c->stream_fd >= 0) {
            size_t want = (c->stream_rem > (uint64_t)CULSE_STREAM_CHUNK)
                ? CULSE_STREAM_CHUNK : (size_t)c->stream_rem;
            if (want == 0U) {
                close(c->stream_fd);
                c->stream_fd = -1;
            } else {
                if (!conn_ensure_tx(c, want)) {
                    conn_close(hub, c);
                    return;
                }
                ssize_t r;
                do {
                    r = read(c->stream_fd, c->tx, want);
                } while (r < 0 && errno == EINTR);
                if (r < 0) {
                    conn_close(hub, c);
                    return;
                }
                if (r == 0) {
                    close(c->stream_fd);
                    c->stream_fd = -1;
                    c->stream_rem = 0ULL;
                } else {
                    c->tx_len = (size_t)r;
                    c->stream_rem -= (uint64_t)r;
                    if (c->stream_rem == 0ULL) {
                        close(c->stream_fd);
                        c->stream_fd = -1;
                    }
                    continue;
                }
            }
        }
        break;
    }
    if (c->tx_off >= c->tx_len && c->stream_fd < 0 && c->close_after_tx) {
        conn_close(hub, c);
        return;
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

        slot->rx = malloc(CULSE_CONN_RX_INIT);
        if (slot->rx == NULL) {
            memset(slot, 0, sizeof(*slot));
            slot->fd = -1;
            slot->stream_fd = -1;
            close(fd);
            continue;
        }
        slot->rx_cap = CULSE_CONN_RX_INIT;
        slot->tx = NULL;
        slot->tx_cap = 0U;
        slot->stream_fd = -1;
        slot->stream_rem = 0ULL;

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
            if (!conn_send_ws_ex(hub, c, CULSE_WS_OP_TEXT, (const uint8_t *)msg, strlen(msg),
                                 CULSE_MAX_LIVE_FRAME_BYTES)) {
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

    poll_mmdb_download(hub);

    if (now_ms - hub->last_renew_ms >= 60000ULL) {
        hub->last_renew_ms = now_ms;
        time_t tt = (time_t)now_utc;
        struct tm g;
        char today[16];
        if (gmtime_r(&tt, &g) != NULL && strftime(today, sizeof(today), "%Y-%m-%d", &g) == 10U) {
            (void)culse_hub_auto_renew(hub, today);
            (void)culse_hub_check_expiry_alerts(hub, today);
        }
    }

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
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub->conns[i].fd = -1;
        hub->conns[i].stream_fd = -1;
    }

    /* culse.ini carries the four install-time keys and nothing else; it is read here once and never written */
    size_t ignored = 0;
    culse_err_t cerr = culse_config_load(config_path, &hub->cfg, &ignored);
    if (cerr != CULSE_OK) {
        culse_config_init_defaults(&hub->cfg);
        CULSE_LOGW("hub", "config %s %s; using defaults", config_path,
                   cerr == CULSE_ERR_IO ? "not found" : "is malformed");
    } else if (ignored > 0U) {
        CULSE_LOGW("hub", "%s: ignored %zu entries; only [hub] listen_addr, listen_port, sqlite_path and "
                          "secrets_file are read, everything else is set in the back office", config_path, ignored);
    }

    culse_auth_init(&hub->auth, hub->cfg.secrets_file);
    /* Used until the secrets file names an admin_user of its own */
    const char *env_user = getenv("CULSE_ADMIN_USER");
    if (env_user != NULL && env_user[0] != '\0') {
        if (culse_auth_username_valid(env_user)) {
            copy_str(hub->auth.admin_user, sizeof(hub->auth.admin_user), env_user);
        } else {
            CULSE_LOGW("hub", "ignoring invalid CULSE_ADMIN_USER (1-32 of A-Z a-z 0-9 _ . -)");
        }
    }
    char gen_pw[64] = "";
    const char *env_pw = getenv("CULSE_ADMIN_PASSWORD");
    culse_err_t err = culse_auth_load_or_bootstrap(&hub->auth, env_pw, gen_pw, sizeof(gen_pw));
    if (err != CULSE_OK) {
        CULSE_LOGE("hub", "auth bootstrap failed (secrets=%s)", hub->cfg.secrets_file);
        culse_hub_destroy(hub);
        return err;
    }
    if (gen_pw[0] != '\0') {
        CULSE_LOGW("hub", "generated initial admin login (save now): username %s, password %s",
                   hub->auth.admin_user, gen_pw);
        culse_wipe(gen_pw, sizeof(gen_pw));
    }

    err = culse_storage_open(hub->cfg.sqlite_path, &hub->storage);
    if (err == CULSE_ERR_UNSUPPORTED) {
        hub->storage = NULL;
        CULSE_LOGW("hub", "built without SQLite: settings, nodes and history live in memory and are lost on exit");
    } else if (err != CULSE_OK) {
        culse_hub_destroy(hub);
        return err;
    }
    /* Settings, TCPing targets and nodes: whatever the back office has stored, defaults otherwise */
    if (hub->storage != NULL) err = culse_storage_config_load(hub->storage, &hub->cfg);
    else err = CULSE_OK;
    if (err != CULSE_OK) {
        CULSE_LOGE("hub", "cannot read configuration from %s", hub->cfg.sqlite_path);
        culse_hub_destroy(hub);
        return err;
    }

    load_node_tokens(hub);

    /* A download cut short by a restart leaves a .part file behind; it is never resumed */
    char mmdb_path[sizeof(hub->cfg.sqlite_path) + 16U];
    char stale[sizeof(mmdb_path) + 8U];
    culse_hub_mmdb_path(hub, mmdb_path, sizeof(mmdb_path));
    if (mmdb_path[0] != '\0') {
        (void)snprintf(stale, sizeof(stale), "%s.part", mmdb_path);
        (void)unlink(stale);
    }

    hub->geoip = culse_geoip_open(mmdb_path);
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
    /* A transfer still in flight is told to stop and cleans up after itself; nothing waits for it */
    culse_fetch_release(hub->mmdb_fetch);
    hub->mmdb_fetch = NULL;
    culse_geoip_close(hub->geoip);
    culse_storage_close(hub->storage);
    culse_wipe(&hub->auth, sizeof(hub->auth));
    free(hub);
}

culse_err_t culse_hub_listen(culse_hub_t *hub, const char *addr_override, uint16_t port_override) {
    if (hub == NULL) return CULSE_ERR_INVAL;
    const char *addr = (addr_override && addr_override[0]) ? addr_override : hub->cfg.listen_addr;
    uint16_t port = (port_override > 0U || addr_override != NULL) ? port_override : hub->cfg.listen_port;

    struct sockaddr_in6 sin6;
    struct sockaddr_in sin4;
    memset(&sin6, 0, sizeof(sin6));
    memset(&sin4, 0, sizeof(sin4));

    bool use_v6 = (inet_pton(AF_INET6, addr, &sin6.sin6_addr) == 1);
    int fd = socket(use_v6 ? AF_INET6 : AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return CULSE_ERR_IO;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    if (use_v6) {
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons(port);
        if (bind(fd, (struct sockaddr *)&sin6, sizeof(sin6)) != 0 || listen(fd, 64) != 0) {
            close(fd);
            return CULSE_ERR_IO;
        }
        socklen_t slen = sizeof(sin6);
        if (getsockname(fd, (struct sockaddr *)&sin6, &slen) == 0) {
            hub->bound_port = ntohs(sin6.sin6_port);
        }
    } else {
        sin4.sin_family = AF_INET;
        sin4.sin_port = htons(port);
        if (inet_pton(AF_INET, addr, &sin4.sin_addr) != 1) {
            sin4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        }
        if (bind(fd, (struct sockaddr *)&sin4, sizeof(sin4)) != 0 || listen(fd, 64) != 0) {
            close(fd);
            return CULSE_ERR_IO;
        }
        socklen_t slen = sizeof(sin4);
        if (getsockname(fd, (struct sockaddr *)&sin4, &slen) == 0) {
            hub->bound_port = ntohs(sin4.sin_port);
        }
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
    CULSE_LOGI("hub", "listening on http://%s%s%s:%u",
               use_v6 ? "[" : "", addr, use_v6 ? "]" : "", hub->bound_port);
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
