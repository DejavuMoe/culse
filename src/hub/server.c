#include "culse/hub.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/version.h"
#include "culse/ws.h"

#include "hub_internal.h"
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

static bool set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

void hub_refresh_sqlite_bytes(culse_hub_t *hub) {
    hub->cached_sqlite_bytes = hub->storage ? culse_storage_disk_bytes(hub->storage) : 0ULL;
}

bool hub_node_id_valid(const char *id) {
    if (id == NULL || id[0] == '\0') return false;
    if (strcmp(id, ".") == 0 || strcmp(id, "..") == 0) return false;
    size_t n = 0;
    for (; id[n] != '\0'; n++) {
        if (n >= 31U) return false;
        unsigned char ch = (unsigned char)id[n];
        if (!isalnum(ch) && ch != '_' && ch != '.' && ch != '-') return false;
    }
    return n > 0U;
}

static void node_set_presence(culse_node_live_t *lv, culse_node_presence_t next, uint64_t now_ms) {
    if (lv == NULL) return;
    lv->presence = next;
    lv->offline_since_ms = (next == CULSE_NODE_OFFLINE_GRACE) ? now_ms : 0ULL;
    lv->grace_extra_ms = 0U;
}

/* The node's agent has just been heard from */
static void node_note_seen(culse_node_live_t *lv, int64_t now_utc) {
    if (lv->last_seen_utc == now_utc) return;
    lv->last_seen_utc = now_utc;
    lv->last_seen_dirty = true;
}

/* Writes one node's last-seen time now (an agent that went away); a failure is retried at the next flush */
static void store_last_seen(culse_hub_t *hub, culse_node_live_t *lv) {
    if (hub->storage == NULL || !lv->last_seen_dirty) return;
    culse_node_seen_t row;
    memset(&row, 0, sizeof(row));
    culse_strlcpy(row.node_id, sizeof(row.node_id), lv->node_id);
    row.last_seen = lv->last_seen_utc;
    if (culse_storage_last_seen_save(hub->storage, &row, 1U) == CULSE_OK) lv->last_seen_dirty = false;
}

culse_alert_cfg_t hub_build_alert_cfg(const culse_hub_t *hub) {
    culse_alert_cfg_t ac;
    memset(&ac, 0, sizeof(ac));
    culse_strlcpy_clean(ac.tg_bot_token, sizeof(ac.tg_bot_token), hub->auth.telegram_bot_token);
    culse_strlcpy_clean(ac.tg_chat_id, sizeof(ac.tg_chat_id), hub->cfg.telegram_chat_id);
    culse_strlcpy_clean(ac.webhook_url, sizeof(ac.webhook_url), hub->cfg.webhook_url);
    culse_strlcpy_clean(ac.webhook_secret, sizeof(ac.webhook_secret), hub->auth.webhook_secret);
    return ac;
}

culse_config_t  *culse_hub_config(culse_hub_t *hub)  { return hub ? &hub->cfg : NULL; }
culse_auth_t    *culse_hub_auth(culse_hub_t *hub)    { return hub ? &hub->auth : NULL; }
culse_storage_t *culse_hub_storage(culse_hub_t *hub) { return hub ? hub->storage : NULL; }
culse_geoip_t   *culse_hub_geoip(culse_hub_t *hub)   { return hub ? hub->geoip : NULL; }
uint16_t         culse_hub_port(const culse_hub_t *hub) { return hub ? hub->bound_port : 0U; }
uint64_t         culse_hub_sqlite_bytes(const culse_hub_t *hub) { return hub ? hub->cached_sqlite_bytes : 0ULL; }

static void rebuild_cfg_live_index(culse_hub_t *hub) {
    for (size_t i = 0; i < CULSE_MAX_NODES; i++) hub->cfg_live_idx[i] = -1;
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        for (size_t j = 0; j < hub->live_count; j++) {
            if (strcmp(hub->cfg.nodes[i].id, hub->live[j].node_id) == 0) {
                hub->cfg_live_idx[i] = (int16_t)j;
                break;
            }
        }
    }
}

static int32_t ping_rtt_ms_val(uint32_t rtt_us, uint8_t ok) {
    if (ok == 0U) return -1;
    uint64_t ms = ((uint64_t)rtt_us + 500ULL) / 1000ULL;
    return (ms > (uint64_t)INT32_MAX) ? INT32_MAX : (int32_t)ms;
}

static void upsert_live_ping_sample(culse_node_live_t *lv, const culse_ping_sample_t *sample) {
    if (lv == NULL || sample == NULL) return;
    for (uint8_t j = 0; j < lv->ping_count && j < CULSE_MAX_PING_TARGETS; j++) {
        if (lv->pings[j].target_id == sample->target_id) {
            lv->pings[j] = *sample;
            return;
        }
    }
    if (lv->ping_count < CULSE_MAX_PING_TARGETS) {
        lv->pings[lv->ping_count++] = *sample;
    }
}

static void record_live_ping_hist(culse_node_live_t *lv, uint16_t target_id,
                                  int64_t ts, uint32_t rtt_us, uint8_t ok) {
    if (lv == NULL || target_id == 0U) return;
    int64_t ts_min = (ts / 60LL) * 60LL;
    int32_t val = ping_rtt_ms_val(rtt_us, ok);

    culse_ping_hist_t *h = NULL;
    for (uint8_t i = 0; i < lv->ping_hist_count && i < CULSE_MAX_PING_TARGETS; i++) {
        if (lv->ping_hist[i].target_id == target_id) {
            h = &lv->ping_hist[i];
            break;
        }
    }
    if (h == NULL) {
        if (lv->ping_hist_count >= CULSE_MAX_PING_TARGETS) return;
        h = &lv->ping_hist[lv->ping_hist_count++];
        memset(h, 0, sizeof(*h));
        h->target_id = target_id;
    }

    if (h->len == 0U) {
        h->head = 0U;
        h->len = 1U;
        h->last_ts_min = ts_min;
        h->rtt_ms[0] = val;
    } else if (ts_min == h->last_ts_min) {
        uint8_t last_idx = (uint8_t)((h->head + h->len - 1U) % CULSE_PING_HIST_CAP);
        h->rtt_ms[last_idx] = val;
    } else if (ts_min > h->last_ts_min) {
        if (h->len < CULSE_PING_HIST_CAP) {
            uint8_t idx = (uint8_t)((h->head + h->len) % CULSE_PING_HIST_CAP);
            h->rtt_ms[idx] = val;
            h->len++;
        } else {
            h->rtt_ms[h->head] = val;
            h->head = (uint8_t)((h->head + 1U) % CULSE_PING_HIST_CAP);
        }
        h->last_ts_min = ts_min;
    }
}

static void on_seed_ping_row(const char *node_id, uint16_t target_id,
                             int64_t ts_min, uint32_t rtt_us, uint8_t ok, void *ud) {
    (void)node_id;
    culse_node_live_t *lv = (culse_node_live_t *)ud;
    record_live_ping_hist(lv, target_id, ts_min, rtt_us, ok);
    culse_ping_sample_t sample = {
        .target_id = target_id,
        .rtt_us = ok ? rtt_us : 0U,
        .ok = ok ? 1U : 0U
    };
    upsert_live_ping_sample(lv, &sample);
}

static void seed_live_ping_hist(culse_hub_t *hub, culse_node_live_t *lv) {
    if (hub == NULL || hub->storage == NULL || lv == NULL) return;
    for (size_t i = 0; i < hub->cfg.ping_count && i < CULSE_MAX_PING_TARGETS; i++) {
        const culse_ping_cfg_t *pc = &hub->cfg.pings[i];
        if (pc->id == 0U) continue;
        (void)culse_storage_load_recent_pings(hub->storage, lv->node_id, pc->id,
                                              CULSE_PING_HIST_CAP,
                                              on_seed_ping_row, lv);
    }
}

culse_node_live_t *culse_hub_find_live(culse_hub_t *hub, const char *node_id, bool create) {
    if (hub == NULL || node_id == NULL || node_id[0] == '\0') return NULL;
    for (size_t i = 0; i < hub->live_count; i++) {
        if (strcmp(hub->live[i].node_id, node_id) == 0) {
            return &hub->live[i];
        }
    }
    if (!create || hub->live_count >= CULSE_MAX_NODES) return NULL;
    size_t idx = hub->live_count++;
    culse_node_live_t *lv = &hub->live[idx];
    memset(lv, 0, sizeof(*lv));
    culse_strlcpy(lv->node_id, sizeof(lv->node_id), node_id);
    if (hub->storage != NULL) {
        (void)culse_storage_load_ledger(hub->storage, node_id, &lv->ledger);
        seed_live_ping_hist(hub, lv);
    }
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        if (strcmp(hub->cfg.nodes[i].id, node_id) == 0) {
            hub->cfg_live_idx[i] = (int16_t)idx;
            break;
        }
    }
    return lv;
}

culse_node_live_t *culse_hub_live_for_cfg_idx(culse_hub_t *hub, size_t cfg_idx) {
    if (hub == NULL || cfg_idx >= hub->cfg.node_count) return NULL;
    int16_t li = hub->cfg_live_idx[cfg_idx];
    if (li >= 0 && (size_t)li < hub->live_count &&
        strcmp(hub->live[li].node_id, hub->cfg.nodes[cfg_idx].id) == 0) {
        return &hub->live[li];
    }
    culse_node_live_t *lv = culse_hub_find_live(hub, hub->cfg.nodes[cfg_idx].id, false);
    if (lv != NULL) {
        hub->cfg_live_idx[cfg_idx] = (int16_t)(lv - hub->live);
    }
    return lv;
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
        if (culse_ipv4_is_public(&a4)) culse_strlcpy(peer4, sizeof(peer4), lv->peer_ip);
    } else if (inet_pton(AF_INET6, lv->peer_ip, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            if (culse_ipv4_is_public(&a4)) (void)inet_ntop(AF_INET, &a4, peer4, sizeof(peer4));
        } else if (culse_ipv6_is_public(&a6)) {
            culse_strlcpy(peer6, sizeof(peer6), lv->peer_ip);
        }
    }

    lv->ip4[0] = '\0';
    lv->ip6[0] = '\0';
    if (peer4[0] != '\0') {
        culse_strlcpy(lv->ip4, sizeof(lv->ip4), peer4);
    } else if (lv->has_hello && inet_pton(AF_INET, lv->hello.ipv4, &a4) == 1 &&
               a4.s_addr != htonl(INADDR_ANY) && (ntohl(a4.s_addr) >> 24U) != 127U) {
        (void)inet_ntop(AF_INET, &a4, lv->ip4, sizeof(lv->ip4));
    }
    if (peer6[0] != '\0') {
        culse_strlcpy(lv->ip6, sizeof(lv->ip6), peer6);
    } else if (lv->has_hello && inet_pton(AF_INET6, lv->hello.ipv6, &a6) == 1 &&
               !IN6_IS_ADDR_UNSPECIFIED(&a6) && !IN6_IS_ADDR_LOOPBACK(&a6) &&
               !IN6_IS_ADDR_LINKLOCAL(&a6) && !IN6_IS_ADDR_V4MAPPED(&a6)) {
        (void)inet_ntop(AF_INET6, &a6, lv->ip6, sizeof(lv->ip6));
    }
}

culse_node_cfg_t *hub_find_node_cfg(culse_hub_t *hub, const char *node_id) {
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        if (strcmp(hub->cfg.nodes[i].id, node_id) == 0) {
            return &hub->cfg.nodes[i];
        }
    }
    return NULL;
}

/*
 * An id for a node added without one: six lowercase letters and digits, the first a letter, so it
 * never reads as a number. It only names the node in URLs and the database; nothing derives it from
 * the node, so it says nothing about how many there are or in what order they were added.
 */
bool hub_gen_node_id(culse_hub_t *hub, char out[NODE_ID_GEN_LEN + 1U]) {
    static const char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (int attempt = 0; attempt < 16; attempt++) {
        size_t n = 0;
        while (n < NODE_ID_GEN_LEN) {
            uint8_t rnd[16];
            if (culse_random_bytes(rnd, sizeof(rnd)) != CULSE_OK) return false;
            for (size_t i = 0; i < sizeof(rnd) && n < NODE_ID_GEN_LEN; i++) {
                /* Rejection sampling keeps every character equally likely */
                size_t span = (n == 0U) ? 26U : 36U;
                size_t limit = 256U - (256U % span);
                if ((size_t)rnd[i] >= limit) continue;
                out[n++] = alnum[(size_t)rnd[i] % span];
            }
        }
        out[NODE_ID_GEN_LEN] = '\0';
        if (hub_find_node_cfg(hub, out) == NULL) return true;
    }
    return false;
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
#define CLEAN_TEXT(field) do {                         \
        char clean_[sizeof(field)];                    \
        culse_strlcpy_clean(clean_, sizeof(clean_), (field)); \
        memcpy((field), clean_, sizeof(clean_));       \
    } while (0)

/*
 * Text a database from an older version may hold cut in the middle of a UTF-8 character (it cut
 * by bytes). It is cleaned once at load, so every answer and every alert built from it is valid.
 */
static void clean_loaded_text(culse_config_t *cfg) {
    CLEAN_TEXT(cfg->site_title);
    CLEAN_TEXT(cfg->mmdb_url);
    CLEAN_TEXT(cfg->telegram_chat_id);
    CLEAN_TEXT(cfg->webhook_url);
    for (size_t i = 0; i < cfg->ping_count && i < CULSE_MAX_PING_TARGETS; i++) {
        CLEAN_TEXT(cfg->pings[i].name);
        CLEAN_TEXT(cfg->pings[i].host);
    }
    for (size_t i = 0; i < cfg->node_count && i < CULSE_MAX_NODES; i++) {
        CLEAN_TEXT(cfg->nodes[i].name);
        CLEAN_TEXT(cfg->nodes[i].public_remark);
        CLEAN_TEXT(cfg->nodes[i].private_remark);
        CLEAN_TEXT(cfg->nodes[i].expires_at);
    }
}

#undef CLEAN_TEXT

bool hub_store_node(culse_hub_t *hub, const culse_node_cfg_t *nd, const uint8_t *token_hash) {
    if (hub->storage == NULL) return true;
    bool ok = culse_storage_node_save(hub->storage, nd, token_hash) == CULSE_OK;
    if (ok) hub_refresh_sqlite_bytes(hub);
    return ok;
}

bool hub_store_settings(culse_hub_t *hub) {
    if (hub->storage == NULL) return true;
    bool ok = culse_storage_settings_save(hub->storage, &hub->cfg) == CULSE_OK;
    if (ok) hub_refresh_sqlite_bytes(hub);
    return ok;
}

/* Drops the cached history of one node, or of every node when node_id is NULL */
static void hist_cache_drop(culse_hub_t *hub, const char *node_id) {
    for (size_t i = 0; i < CULSE_HIST_CACHE_SLOTS; i++) {
        hist_cache_t *e = &hub->hist_cache[i];
        if (e->json == NULL || (node_id != NULL && strcmp(e->node_id, node_id) != 0)) continue;
        free(e->json);
        memset(e, 0, sizeof(*e));
    }
}

const char *hub_hist_cache_get(culse_hub_t *hub, const char *node_id, const char *range, uint64_t now_ms) {
    for (size_t i = 0; i < CULSE_HIST_CACHE_SLOTS; i++) {
        const hist_cache_t *e = &hub->hist_cache[i];
        if (e->json != NULL && now_ms < e->expires_ms &&
            strcmp(e->node_id, node_id) == 0 && strcmp(e->range, range) == 0) {
            return e->json;
        }
    }
    return NULL;
}

/* Takes ownership of json. Short ranges change quickly; a year changes little in half an hour */
void hub_hist_cache_put(culse_hub_t *hub, const char *node_id, const char *range, char *json, uint64_t now_ms) {
    uint64_t ttl_ms = 30000ULL;
    if (strcmp(range, "7d") == 0 || strcmp(range, "30d") == 0) ttl_ms = 300000ULL;
    else if (strcmp(range, "1y") == 0) ttl_ms = 1800000ULL;
    hist_cache_t *slot = &hub->hist_cache[0];
    for (size_t i = 0; i < CULSE_HIST_CACHE_SLOTS; i++) {
        hist_cache_t *e = &hub->hist_cache[i];
        bool same = e->json != NULL && strcmp(e->node_id, node_id) == 0 && strcmp(e->range, range) == 0;
        if (same || e->json == NULL || now_ms >= e->expires_ms) { slot = e; break; }
        if (e->expires_ms < slot->expires_ms) slot = e; /* else the one closest to expiring */
    }
    free(slot->json);
    memset(slot, 0, sizeof(*slot));
    culse_strlcpy(slot->node_id, sizeof(slot->node_id), node_id);
    culse_strlcpy(slot->range, sizeof(slot->range), range);
    slot->expires_ms = now_ms + ttl_ms;
    slot->json = json;
}

bool hub_store_pings(culse_hub_t *hub) {
    if (hub->storage == NULL) return true;
    bool ok = culse_storage_pings_save(hub->storage, &hub->cfg) == CULSE_OK;
    if (ok) {
        hub_refresh_sqlite_bytes(hub);
        hist_cache_drop(hub, NULL); /* a removed target's history is gone */
    }
    return ok;
}

static bool ip_str_is_public(const char *ip) {
    if (ip == NULL || ip[0] == '\0') return false;
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, ip, &a4) == 1) return culse_ipv4_is_public(&a4);
    if (inet_pton(AF_INET6, ip, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            return culse_ipv4_is_public(&a4);
        }
        return culse_ipv6_is_public(&a6);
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
    culse_node_cfg_t *nd = hub_find_node_cfg(hub, lv->node_id);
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
    culse_strlcpy(next.region, sizeof(next.region), r.region);
    next.lat = r.lat;
    next.lon = r.lon;
    next.has_coords = r.has_coords;
    if (!hub_store_node(hub, &next, NULL)) return;
    *nd = next;
    CULSE_LOGI("hub", "region resolved: node=%s region=%s", nd->id, nd->region);
}

/*
 * epoll event data for a connection: slot index + 1 in the low half (0 is the listening socket),
 * the slot's generation in the high half. A slot closed and handed to a new connection while
 * events for the old one are still waiting in the same epoll_wait batch has moved on to another
 * generation, so those events are recognised as stale and dropped.
 */
uint64_t hub_conn_key(const culse_hub_t *hub, const hub_conn_t *c) {
    size_t idx = (size_t)(c - hub->conns);
    return ((uint64_t)hub->conn_gen[idx] << 32U) | (uint64_t)(idx + 1U);
}

hub_conn_t *hub_conn_from_key(culse_hub_t *hub, uint64_t key) {
    uint64_t idx1 = key & 0xFFFFFFFFULL;
    if (idx1 == 0ULL || idx1 > CULSE_MAX_CONNS) return NULL;
    size_t idx = (size_t)(idx1 - 1ULL);
    hub_conn_t *c = &hub->conns[idx];
    if (c->state == CONN_ST_UNUSED || hub->conn_gen[idx] != (uint32_t)(key >> 32U)) return NULL;
    return c;
}

static bool conn_wants_read(hub_conn_state_t st) {
    return st == CONN_ST_HTTP_READING || st == CONN_ST_WS_AGENT || st == CONN_ST_WS_LIVE;
}

static void conn_update_epoll(culse_hub_t *hub, hub_conn_t *c) {
    if (hub->epfd < 0 || c->fd < 0) return;
    uint32_t mask = conn_wants_read(c->state) ? EPOLLIN : 0U;
    if (c->tx_len > c->tx_off || c->state == CONN_ST_HTTP_STREAMING) {
        mask |= EPOLLOUT;
    }
    if (mask == c->epoll_mask) return;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = mask;
    ev.data.u64 = hub_conn_key(hub, c);
    if (epoll_ctl(hub->epfd, EPOLL_CTL_MOD, c->fd, &ev) == 0) {
        c->epoll_mask = mask;
    }
}

void hub_conn_transition(culse_hub_t *hub, hub_conn_t *c, hub_conn_state_t next) {
    if (c == NULL || c->state == CONN_ST_UNUSED) return;
    c->state = next;
    if ((next == CONN_ST_HTTP_DRAINING || next == CONN_ST_WS_CLOSING) && c->tx_len <= c->tx_off) {
        hub_conn_close(hub, c);
        return;
    }
    conn_update_epoll(hub, c);
}

/* An agent connection is going away: its node starts its offline grace period */
static void agent_conn_gone(culse_hub_t *hub, hub_conn_t *c) {
    if (c->state != CONN_ST_WS_AGENT || c->node_id[0] == '\0') return;
    culse_node_live_t *lv = culse_hub_find_live(hub, c->node_id, false);
    if (lv != NULL) {
        node_set_presence(lv, CULSE_NODE_OFFLINE_GRACE, culse_now_mono_ms());
        store_last_seen(hub, lv);
        CULSE_LOGI("hub", "agent disconnected: node=%s", c->node_id);
    }
    c->node_id[0] = '\0';
}

void hub_conn_close_ex(culse_hub_t *hub, hub_conn_t *c, bool notify_disconnect) {
    if (c == NULL || c->state == CONN_ST_UNUSED) return;
    if (notify_disconnect) agent_conn_gone(hub, c);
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

void hub_conn_close(culse_hub_t *hub, hub_conn_t *c) {
    hub_conn_close_ex(hub, c, true);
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

bool hub_conn_queue_tx(culse_hub_t *hub, hub_conn_t *c, const uint8_t *data, size_t len) {
    if (len == 0U) return true;
    /* Optimistic direct non-blocking send when nothing is queued: zero alloc, zero copy, zero epoll_ctl */
    if (c->tx_len <= c->tx_off && c->fd >= 0) {
        size_t sent = 0U;
        while (sent < len) {
            ssize_t n = send(c->fd, data + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                return false;
            }
            if (n == 0) return false;
            sent += (size_t)n;
        }
        if (sent > 0U) c->last_activity_ms = culse_now_mono_ms();
        if (sent == len) {
            c->tx_len = 0U;
            c->tx_off = 0U;
            return true;
        }
        data += sent;
        len -= sent;
    }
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
    bool ok = (err == CULSE_OK) && hub_conn_queue_tx(hub, c, frame, flen);
    free(frame);
    return ok;
}

static bool conn_send_ws(culse_hub_t *hub, hub_conn_t *c, uint8_t opcode,
                         const uint8_t *payload, size_t len) {
    return conn_send_ws_ex(hub, c, opcode, payload, len, CULSE_MAX_FRAME_BYTES);
}

void hub_send_http(culse_hub_t *hub, hub_conn_t *c,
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
        size_t hlen = (size_t)hn;
        if (body != NULL && body_len > 0U && hlen + body_len <= 4096U) {
            uint8_t combined[4096];
            memcpy(combined, hdr, hlen);
            memcpy(combined + hlen, body, body_len);
            if (!hub_conn_queue_tx(hub, c, combined, hlen + body_len)) {
                hub_conn_close(hub, c);
                return;
            }
        } else {
            if (!hub_conn_queue_tx(hub, c, (const uint8_t *)hdr, hlen) ||
                (body != NULL && body_len > 0U && !hub_conn_queue_tx(hub, c, body, body_len))) {
                hub_conn_close(hub, c);
                return;
            }
        }
    }
    hub_conn_transition(hub, c, CONN_ST_HTTP_DRAINING);
}

void hub_send_json(culse_hub_t *hub, hub_conn_t *c, int status, const char *st_text,
                   const char *extra_headers, const char *json) {
    hub_send_http(hub, c, status, st_text, "application/json; charset=utf-8",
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
        culse_strlcpy(dst->host, sizeof(dst->host), p->host);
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

void hub_push_ping_config_all(culse_hub_t *hub) {
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (hub->conns[i].state == CONN_ST_WS_AGENT) {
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
    culse_strlcpy(l->v[l->n].node_id, sizeof(l->v[l->n].node_id), node_id);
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

            const culse_node_cfg_t *cur = hub_find_node_cfg(hub, s->node_id);
            culse_node_cfg_t nd;
            if (cur != NULL) {
                nd = *cur;
            } else {
                if (hub->cfg.node_count >= CULSE_MAX_NODES) { failed++; continue; }
                culse_node_cfg_init(&nd, s->node_id);
                nd.hidden = true;
            }
            if (!hub_store_node(hub, &nd, s->token_hash)) { failed++; continue; }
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
    uint8_t hkeep = 0U;
    for (uint8_t i = 0; i < lv->ping_hist_count && i < CULSE_MAX_PING_TARGETS; i++) {
        if (ping_target_known(hub, lv->ping_hist[i].target_id)) {
            lv->ping_hist[hkeep++] = lv->ping_hist[i];
        }
    }
    lv->ping_hist_count = hkeep;
}

/* Samples waiting for the next batch and live node state must drop any target that is gone */
void hub_forget_unknown_ping_samples(culse_hub_t *hub) {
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
void hub_forget_node(culse_hub_t *hub, const char *node_id) {
    hist_cache_drop(hub, node_id);
    for (size_t i = 0; i < hub->live_count; i++) {
        if (strcmp(hub->live[i].node_id, node_id) != 0) continue;
        if (i + 1U < hub->live_count) {
            memmove(&hub->live[i], &hub->live[i + 1U], (hub->live_count - i - 1U) * sizeof(hub->live[0]));
        }
        hub->live_count--;
        break;
    }
    rebuild_cfg_live_index(hub);
    size_t keep = 0;
    for (size_t i = 0; i < hub->flush_acc_cnt; i++) {
        if (strcmp(hub->flush_acc[i].node_id, node_id) != 0) hub->flush_acc[keep++] = hub->flush_acc[i];
    }
    hub->flush_acc_cnt = keep;
    keep = 0;
    for (size_t i = 0; i < hub->flush_ping_cnt; i++) {
        if (strcmp(hub->flush_pings[i].node_id, node_id) != 0) hub->flush_pings[keep++] = hub->flush_pings[i];
    }
    hub->flush_ping_cnt = keep;
}

/*
 * Billed bytes as a percentage of a quota in GiB, not capped at 100. Safe for any stored quota: a
 * database from an older version may hold one so large that quota_gb << 30 wraps (to 0 for
 * multiples of 2^34), which the hub now refuses to store (TRAFFIC_QUOTA_GB_MAX).
 */
static uint64_t quota_used_pct(uint64_t billed, uint64_t quota_gb) {
    if (quota_gb == 0ULL) return 0ULL;
    uint64_t quota_b = (quota_gb > (UINT64_MAX >> 30U)) ? UINT64_MAX : (quota_gb << 30U);
    if (billed <= UINT64_MAX / 100ULL) return (billed * 100ULL) / quota_b;
    return billed / (quota_b / 100ULL); /* quota_b >= 2^30, so the divisor is never 0 */
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

static void flush_soon(culse_hub_t *hub);

static void coalesce_metric_sample(culse_hub_t *hub, const char *node_id, int64_t now_utc,
                                   const culse_msg_metrics_t *m) {
    int64_t ts_min = (now_utc / 60LL) * 60LL;
    uint8_t mem_pct  = culse_pct_u64(m->mem_used_bytes, m->mem_total_bytes);
    uint8_t zram_pct = culse_pct_u64(m->zram_orig_bytes, m->zram_total_bytes);
    uint8_t swap_pct = culse_pct_u64(m->swap_used_bytes, m->swap_total_bytes);

    for (size_t i = 0; i < hub->flush_acc_cnt; i++) {
        metric_acc_t *a = &hub->flush_acc[i];
        if (a->ts_min == ts_min && strcmp(a->node_id, node_id) == 0) {
            a->samples++;
            a->cpu_sum   += m->cpu_permille;
            a->mem_sum   += mem_pct;
            a->zram_sum  += zram_pct;
            a->swap_sum  += swap_pct;
            a->load1_sum += m->load1_x100;
            /* Rates are raw 64-bit values from the agent: a sum must not wrap into a small mean */
            a->rx_sum     = sat_add_u64(a->rx_sum, m->net_rx_bps);
            a->tx_sum     = sat_add_u64(a->tx_sum, m->net_tx_bps);
            a->tcp_sum   += m->tcp_conns;
            a->udp_sum   += m->udp_conns;
            return;
        }
    }
    if (hub->flush_acc_cnt >= CULSE_FLUSH_METRICS_CAP) {
        flush_soon(hub);
        if (hub->flush_acc_cnt >= CULSE_FLUSH_METRICS_CAP) return;
    }
    metric_acc_t *a = &hub->flush_acc[hub->flush_acc_cnt++];
    memset(a, 0, sizeof(*a));
    culse_strlcpy(a->node_id, sizeof(a->node_id), node_id);
    a->ts_min    = ts_min;
    a->samples   = 1U;
    a->cpu_sum   = m->cpu_permille;
    a->mem_sum   = mem_pct;
    a->zram_sum  = zram_pct;
    a->swap_sum  = swap_pct;
    a->load1_sum = m->load1_x100;
    a->rx_sum    = m->net_rx_bps;
    a->tx_sum    = m->net_tx_bps;
    a->tcp_sum   = m->tcp_conns;
    a->udp_sum   = m->udp_conns;
}

culse_err_t culse_hub_flush_now(culse_hub_t *hub) {
    if (hub == NULL || hub->storage == NULL) return CULSE_OK;

    for (size_t i = 0; i < hub->flush_acc_cnt; i++) {
        const metric_acc_t *a = &hub->flush_acc[i];
        culse_metric_row_t *r = &hub->flush_rows[i];
        uint64_t n = a->samples > 0U ? (uint64_t)a->samples : 1ULL;
        memset(r, 0, sizeof(*r));
        culse_strlcpy(r->node_id, sizeof(r->node_id), a->node_id);
        r->ts           = a->ts_min;
        r->cpu_permille = (uint16_t)(a->cpu_sum / n);
        r->mem_pct      = (uint8_t)(a->mem_sum / n);
        r->zram_pct     = (uint8_t)(a->zram_sum / n);
        r->swap_pct     = (uint8_t)(a->swap_sum / n);
        r->load1_x100   = (uint16_t)(a->load1_sum / n);
        r->rx_bps       = a->rx_sum / n;
        r->tx_bps       = a->tx_sum / n;
        r->tcp_conns    = (uint32_t)(a->tcp_sum / n);
        r->udp_conns    = (uint32_t)(a->udp_sum / n);
        r->samples      = a->samples;
    }

    size_t dcnt = 0;
    for (size_t i = 0; i < hub->live_count; i++) {
        if (hub->live[i].ledger_dirty) {
            hub->flush_ledgers[dcnt] = hub->live[i].ledger;
            hub->flush_ledger_idx[dcnt] = i;
            dcnt++;
        }
    }

    culse_err_t err = culse_storage_flush_batch(
        hub->storage,
        hub->flush_rows, hub->flush_acc_cnt,
        hub->flush_pings, hub->flush_ping_cnt,
        hub->flush_ledgers, dcnt);
    if (err == CULSE_OK) {
        /* Clear dirty flags only after the WAL transaction has committed */
        for (size_t i = 0; i < dcnt; i++) {
            size_t li = hub->flush_ledger_idx[i];
            if (li < hub->live_count) hub->live[li].ledger_dirty = false;
        }
        hub->flush_acc_cnt = 0U;
        hub->flush_ping_cnt = 0U;
        hub->last_flush_ms = culse_now_mono_ms();
        if (hub->flush_failures > 0U) {
            CULSE_LOGI("hub", "history flush recovered after %u failed attempts", hub->flush_failures);
        }
        hub->flush_failures = 0U;
        hub->flush_retry_at_ms = 0ULL;
        /* When each node was last heard from, so a restart knows which nodes it has seen */
        size_t scnt = 0;
        for (size_t i = 0; i < hub->live_count; i++) {
            const culse_node_live_t *lv = &hub->live[i];
            if (!lv->last_seen_dirty) continue;
            culse_strlcpy(hub->flush_seen[scnt].node_id, sizeof(hub->flush_seen[scnt].node_id), lv->node_id);
            hub->flush_seen[scnt].last_seen = lv->last_seen_utc;
            hub->flush_seen_idx[scnt] = i;
            scnt++;
        }
        if (culse_storage_last_seen_save(hub->storage, hub->flush_seen, scnt) == CULSE_OK) {
            for (size_t i = 0; i < scnt; i++) hub->live[hub->flush_seen_idx[i]].last_seen_dirty = false;
        }
        hub_refresh_sqlite_bytes(hub);
    } else {
        /* Retried after 1, 2, 4 ... 60 s, not on every frame that finds the buffers full */
        hub->flush_failures++;
        uint32_t shift = hub->flush_failures > 7U ? 6U : hub->flush_failures - 1U;
        uint64_t wait_ms = 1000ULL << shift;
        if (wait_ms > FLUSH_BACKOFF_MAX_MS) wait_ms = FLUSH_BACKOFF_MAX_MS;
        hub->flush_retry_at_ms = culse_now_mono_ms() + wait_ms;
        CULSE_LOGW("hub", "history flush failed (%u in a row); buffered samples are kept, next try in %llu s",
                   hub->flush_failures, (unsigned long long)(wait_ms / 1000ULL));
    }
    return err;
}

uint32_t culse_hub_flush_failures(const culse_hub_t *hub) {
    return hub != NULL ? hub->flush_failures : 0U;
}

/* An automatic flush (buffer high-water mark, periodic): skipped while a failing one backs off */
static void flush_soon(culse_hub_t *hub) {
    if (hub->flush_failures > 0U && culse_now_mono_ms() < hub->flush_retry_at_ms) return;
    (void)culse_hub_flush_now(hub);
}

static void handle_agent_binary(culse_hub_t *hub, hub_conn_t *c, const uint8_t *pl, size_t plen) {
    culse_wire_hdr_t hdr;
    if (culse_wire_peek_header(pl, plen, &hdr) != CULSE_OK) return;

    culse_node_live_t *lv = culse_hub_find_live(hub, c->node_id, true);
    if (lv == NULL) return;
    int64_t now = culse_now_utc_sec();
    node_set_presence(lv, CULSE_NODE_ONLINE, 0ULL);
    node_note_seen(lv, now);

    if (hdr.type == CULSE_MSG_HELLO) {
        /* Decoded aside: a HELLO that fails to decode leaves the last good one in place */
        culse_msg_hello_t hello;
        if (culse_wire_decode_hello(pl, plen, &hdr, &hello) == CULSE_OK) {
            lv->hello = hello;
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
        const culse_node_cfg_t *nc = hub_find_node_cfg(hub, c->node_id);
        uint8_t reset_day = nc ? nc->reset_day : 1U;
        culse_ledger_apply_sample(&lv->ledger, now, reset_day,
                                  lv->has_hello ? lv->hello.boot_id : "",
                                  m.iface_hash, m.net_rx_total, m.net_tx_total);
        lv->ledger_dirty = true;

        /* Check cycle traffic threshold alert once per cycle */
        if (nc != NULL && nc->traffic_quota_gb > 0ULL && hub->cfg.traffic_warn_pct > 0U) {
            uint64_t billed = culse_ledger_billed_bytes(&lv->ledger, nc->billing_mode);
            uint64_t pct = quota_used_pct(billed, nc->traffic_quota_gb);
            if (pct >= hub->cfg.traffic_warn_pct && lv->ledger.alerted_pct < hub->cfg.traffic_warn_pct) {
                char msg[256];
                (void)snprintf(msg, sizeof(msg),
                               "[culse] Traffic alert: %s reached %llu%% of %llu GiB (%s cycle)",
                               nc->name, (unsigned long long)pct,
                               (unsigned long long)nc->traffic_quota_gb,
                               culse_billing_mode_to_str(nc->billing_mode));
                culse_alert_cfg_t ac = hub_build_alert_cfg(hub);
                /* Not taken (queue full): the next sample offers it again */
                if (culse_alert_dispatch_async(&ac, "traffic_threshold", nc->id, msg)) {
                    lv->ledger.alerted_pct = hub->cfg.traffic_warn_pct;
                }
                culse_wipe(&ac, sizeof(ac));
            }
        }

        /* Coalesce sample into per-minute accumulator for 60s batched SQLite flush */
        coalesce_metric_sample(hub, c->node_id, now, &m);
        if (hub->flush_acc_cnt >= (CULSE_FLUSH_METRICS_CAP * 4U) / 5U) {
            flush_soon(hub);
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
            upsert_live_ping_sample(lv, &pr.items[i]);
            record_live_ping_hist(lv, pr.items[i].target_id, now, pr.items[i].rtt_us, pr.items[i].ok);
            if (hub->flush_ping_cnt < CULSE_FLUSH_PINGS_CAP) {
                culse_ping_row_t *prow = &hub->flush_pings[hub->flush_ping_cnt++];
                culse_strlcpy(prow->node_id, sizeof(prow->node_id), c->node_id);
                prow->target_id = pr.items[i].target_id;
                prow->ts = now;
                prow->rtt_us = pr.items[i].rtt_us;
                prow->ok = pr.items[i].ok;
            }
        }
        if (hub->flush_ping_cnt >= (CULSE_FLUSH_PINGS_CAP * 4U) / 5U) {
            flush_soon(hub);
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
        culse_strlcpy(out, cap, ".");
    } else if (slash == p) {
        culse_strlcpy(out, cap, "/");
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
    if (hub == NULL) return;
    if (hub->mmdb_state == MMDB_ST_DOWNLOADING && hub->mmdb_fetch != NULL) {
        culse_fetch_status(hub->mmdb_fetch, out);
        /* Report "running" until this thread adopts the finished file on the epoll tick */
        if (out->state == CULSE_FETCH_DONE) out->state = CULSE_FETCH_RUNNING;
        return;
    }
    if (hub->mmdb_state == MMDB_ST_DONE || hub->mmdb_state == MMDB_ST_ERROR) {
        *out = hub->mmdb_last_st;
    }
}

/*
 * Runs on the epoll thread only. The worker just leaves a verified file behind at the fixed path;
 * remembering the link, reopening the GeoIP reader and re-resolving the nodes happens here.
 */
void hub_poll_mmdb_download(culse_hub_t *hub) {
    if (hub->mmdb_state != MMDB_ST_DOWNLOADING || hub->mmdb_fetch == NULL) return;
    culse_fetch_status_t st;
    culse_fetch_status(hub->mmdb_fetch, &st);
    if (st.state == CULSE_FETCH_RUNNING) return;

    hub->mmdb_last_st = st;
    if (st.state == CULSE_FETCH_DONE) {
        hub->mmdb_state = MMDB_ST_DONE;
        culse_strlcpy_clean(hub->cfg.mmdb_url, sizeof(hub->cfg.mmdb_url), culse_fetch_url(hub->mmdb_fetch));
        if (!hub_store_settings(hub)) CULSE_LOGE("hub", "mmdb link not saved; it is kept until the next restart");
        culse_geoip_close(hub->geoip);
        hub->geoip = culse_geoip_open(culse_fetch_dest(hub->mmdb_fetch));
        CULSE_LOGI("hub", "mmdb downloaded: %s (%llu bytes)", culse_fetch_dest(hub->mmdb_fetch),
                   (unsigned long long)st.received);
        for (size_t i = 0; i < hub->live_count; i++) refresh_node_geo(hub, &hub->live[i]);
    } else {
        hub->mmdb_state = MMDB_ST_ERROR;
    }
    culse_fetch_release(hub->mmdb_fetch);
    hub->mmdb_fetch = NULL;
}

/* Runs on the epoll thread only: keeps the outcome of a finished test message and lets the worker go */

void culse_hub_alert_test_status(culse_hub_t *hub, culse_alert_test_status_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (hub == NULL) return;
    if (hub->alert_test != NULL) culse_alert_test_status(hub->alert_test, out);
    else *out = hub->alert_test_last;
}

size_t culse_hub_auto_renew(culse_hub_t *hub, const char *today) {
    if (hub == NULL || today == NULL) return 0U;
    size_t changed = 0;
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        culse_node_cfg_t *nd = &hub->cfg.nodes[i];
        if (!nd->auto_renew || nd->expires_at[0] == '\0' || nd->bill_cycle == CULSE_CYCLE_ONCE) continue;
        /* A node that is still reporting is evidently still paid for; a silent one keeps its date */
        const culse_node_live_t *lv = culse_hub_live_for_cfg_idx(hub, i);
        if (!culse_node_is_online(lv)) continue;
        char next[11];
        if (!culse_bill_next_expiry(nd->expires_at, nd->bill_cycle, today, next)) continue;
        culse_node_cfg_t renewed = *nd;
        culse_strlcpy(renewed.expires_at, sizeof(renewed.expires_at), next);
        if (!hub_store_node(hub, &renewed, NULL)) continue; /* still due, so the next tick tries again */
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
        char msg[256];
        if (days == 0) {
            (void)snprintf(msg, sizeof(msg), "[culse] Expiry reminder: %s (%s) expires today (%s)",
                           nd->name, nd->id, nd->expires_at);
        } else {
            (void)snprintf(msg, sizeof(msg), "[culse] Expiry reminder: %s (%s) expires on %s (in %d day%s)",
                           nd->name, nd->id, nd->expires_at, days, days == 1 ? "" : "s");
        }
        culse_alert_cfg_t ac = hub_build_alert_cfg(hub);
        bool taken = culse_alert_dispatch_async(&ac, "node_expiry", nd->id, msg);
        culse_wipe(&ac, sizeof(ac));
        if (!taken) continue; /* queue full: the next check offers it again */
        culse_strlcpy(lv->expiry_alerted_date, sizeof(lv->expiry_alerted_date), nd->expires_at);
        sent++;
    }
    return sent;
}

bool hub_peer_is_loopback(const char *ip) {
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

void hub_ws_upgrade_agent(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req) {
    char bearer[160];
    char node_id[32];
    if (!culse_http_bearer_token(req->headers, req->num_headers, bearer, sizeof(bearer)) ||
        !culse_auth_verify_node_token(&hub->auth, bearer, node_id, sizeof(node_id))) {
        culse_wipe(bearer, sizeof(bearer));
        hub_send_json(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_token\"}");
        return;
    }
    culse_wipe(bearer, sizeof(bearer));

    const char *wskey = NULL;
    size_t wskey_len = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "Sec-WebSocket-Key", &wskey, &wskey_len) ||
        wskey_len == 0U || wskey_len >= 64U) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_ws_key\"}");
        return;
    }
    char key_z[64];
    memcpy(key_z, wskey, wskey_len);
    key_z[wskey_len] = '\0';

    char accept_key[CULSE_WS_ACCEPT_B64_LEN + 1U];
    if (culse_ws_accept_key(key_z, accept_key, sizeof(accept_key)) != CULSE_OK) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_ws_key\"}");
        return;
    }

    char upg[256];
    int n = snprintf(upg, sizeof(upg),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n",
                     accept_key);
    if (n <= 0 || (size_t)n >= sizeof(upg) || !hub_conn_queue_tx(hub, c, (const uint8_t *)upg, (size_t)n)) {
        hub_conn_close(hub, c);
        return;
    }

    /* Replace any prior live connection for the same node only after 101 is queued */
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (&hub->conns[i] != c && hub->conns[i].state == CONN_ST_WS_AGENT &&
            strcmp(hub->conns[i].node_id, node_id) == 0) {
            hub_conn_close_ex(hub, &hub->conns[i], false);
        }
    }

    culse_strlcpy(c->node_id, sizeof(c->node_id), node_id);
    c->last_activity_ms = culse_now_mono_ms();
    hub_conn_transition(hub, c, CONN_ST_WS_AGENT);

    char client_ip[64];
    hub_req_agent_ip(c, req, client_ip, sizeof(client_ip));

    culse_node_live_t *lv = culse_hub_find_live(hub, node_id, true);
    if (lv != NULL) {
        node_set_presence(lv, CULSE_NODE_ONLINE, 0ULL);
        node_note_seen(lv, culse_now_utc_sec());
        culse_strlcpy(lv->peer_ip, sizeof(lv->peer_ip), client_ip);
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

void hub_ws_upgrade_live(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req) {
    bool is_admin = hub_req_is_admin(hub, req);
    char client_ip[64] = "";
    if (!is_admin) {
        hub_req_client_ip(c, req, client_ip, sizeof(client_ip));
        /* Still loopback: a proxy that names no client, so every visitor would share one address */
        bool per_client = !hub_peer_is_loopback(client_ip);
        size_t anon_cnt = 0, from_client = 0;
        for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
            const hub_conn_t *o = &hub->conns[i];
            if (o->state != CONN_ST_WS_LIVE || o->is_admin) continue;
            anon_cnt++;
            if (per_client && strcmp(o->client_ip, client_ip) == 0) from_client++;
        }
        if (anon_cnt >= CULSE_MAX_ANON_WS || from_client >= CONN_LIVE_PER_CLIENT) {
            hub_send_json(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"ws_limit\"}");
            return;
        }
    }

    const char *wskey = NULL;
    size_t wskey_len = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "Sec-WebSocket-Key", &wskey, &wskey_len) ||
        wskey_len == 0U || wskey_len >= 64U) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"missing_ws_key\"}");
        return;
    }
    char key_z[64];
    memcpy(key_z, wskey, wskey_len);
    key_z[wskey_len] = '\0';

    char accept_key[CULSE_WS_ACCEPT_B64_LEN + 1U];
    if (culse_ws_accept_key(key_z, accept_key, sizeof(accept_key)) != CULSE_OK) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_ws_key\"}");
        return;
    }

    char upg[256];
    int n = snprintf(upg, sizeof(upg),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n",
                     accept_key);
    if (n <= 0 || (size_t)n >= sizeof(upg) || !hub_conn_queue_tx(hub, c, (const uint8_t *)upg, (size_t)n)) {
        hub_conn_close(hub, c);
        return;
    }

    c->is_admin = is_admin;
    memcpy(c->client_ip, client_ip, sizeof(c->client_ip));
    c->last_activity_ms = culse_now_mono_ms();
    hub_conn_transition(hub, c, CONN_ST_WS_LIVE);

    char *snap = culse_proj_state_json_ex(hub, is_admin, false);
    if (snap != NULL) {
        (void)conn_send_ws_ex(hub, c, CULSE_WS_OP_TEXT, (const uint8_t *)snap, strlen(snap),
                              CULSE_MAX_LIVE_FRAME_BYTES);
        free(snap);
    }
}

/* Strict RFC 9112 framing check: reject Transfer-Encoding, duplicate or malformed Content-Length. */
static int parse_strict_content_length(const culse_http_req_t *req, size_t *out_len) {
    *out_len = 0U;
    bool seen_cl = false;
    for (size_t i = 0; i < req->num_headers; i++) {
        const culse_http_hdr_t *h = &req->headers[i];
        if (culse_ieq_slice(h->name, h->name_len, "Transfer-Encoding")) {
            return -400;
        }
        if (culse_ieq_slice(h->name, h->name_len, "Content-Length")) {
            if (seen_cl || h->value_len == 0U || h->value_len > 19U) return -400;
            uint64_t val = 0ULL;
            for (size_t k = 0; k < h->value_len; k++) {
                if (!isdigit((unsigned char)h->value[k])) return -400;
                val = val * 10ULL + (uint64_t)(h->value[k] - '0');
                if (val > CULSE_HTTP_MAX_BODY) return -413;
            }
            *out_len = (size_t)val;
            seen_cl = true;
        }
    }
    return 0;
}

static void process_http_request(culse_hub_t *hub, hub_conn_t *c);

/* Runs deferred requests, starting where the last scan stopped; true while any is still waiting. */
static bool run_deferred_requests(culse_hub_t *hub) {
    bool waiting = false;
    for (size_t k = 0; k < CULSE_MAX_CONNS; k++) {
        size_t i = (hub->defer_cursor + k) % CULSE_MAX_CONNS;
        hub_conn_t *c = &hub->conns[i];
        if (c->state != CONN_ST_HTTP_READING || !c->deferred) continue;
        if (hub->kdf_used_tick == hub->loop_tick) {
            waiting = true;
            continue;
        }
        hub->defer_cursor = (i + 1U) % CULSE_MAX_CONNS;
        process_http_request(hub, c);
        if (c->state == CONN_ST_HTTP_READING && c->deferred) waiting = true;
    }
    return waiting;
}

/*
 * Parses the request buffered on an HTTP connection and answers it once head and body are in.
 * A request deferred to the next tick (Argon2 slot taken) keeps its bytes and is run again from
 * run_deferred_requests.
 */
static void process_http_request(culse_hub_t *hub, hub_conn_t *c) {
    culse_http_req_t req;
    culse_http_parse_status_t pr = culse_http_parse_request((const char *)c->rx, c->rx_len, &req);
    if (pr == CULSE_HTTP_NEED_MORE) return;
    if (pr == CULSE_HTTP_ERR) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_http\"}");
        return;
    }
    size_t content_len = 0;
    int cl_rc = parse_strict_content_length(&req, &content_len);
    if (cl_rc == -413) {
        hub_send_json(hub, c, 413, "Payload Too Large", NULL, "{\"error\":\"body_limit\"}");
        return;
    }
    if (cl_rc < 0) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_http\"}");
        return;
    }
    if (c->rx_len < req.head_len + content_len) {
        return; /* wait for full body */
    }

    const char *body = (const char *)(c->rx + req.head_len);
    size_t consumed = req.head_len + content_len;
    c->deferred = false;
    hub_http_dispatch(hub, c, &req, body, content_len);
    if (c->state == CONN_ST_UNUSED || c->deferred) return;

    size_t rem = c->rx_len - consumed;
    if (rem > 0U) memmove(c->rx, c->rx + consumed, rem);
    c->rx_len = rem;
    /* Live viewers only send tiny control frames: shrink 8 KiB rx buffer down to 512 B. */
    if (c->state == CONN_ST_WS_LIVE && c->rx_len == 0U && c->rx_cap > 512U) {
        uint8_t *small = realloc(c->rx, 512U);
        if (small != NULL) {
            c->rx = small;
            c->rx_cap = 512U;
        }
    }
}

static void on_conn_readable(culse_hub_t *hub, hub_conn_t *c) {
    if (!conn_wants_read(c->state)) return;

    for (;;) {
        if (c->rx_len >= c->rx_cap) {
            if (c->rx_cap >= CULSE_CONN_RX_CAP) {
                hub_conn_close(hub, c);
                return;
            }
            size_t ncap = c->rx_cap ? (c->rx_cap * 2U) : CULSE_CONN_RX_INIT;
            if (ncap > CULSE_CONN_RX_CAP) ncap = CULSE_CONN_RX_CAP;
            uint8_t *nbuf = realloc(c->rx, ncap);
            if (nbuf == NULL) {
                hub_conn_close(hub, c);
                return;
            }
            c->rx = nbuf;
            c->rx_cap = ncap;
        }
        ssize_t n = recv(c->fd, c->rx + c->rx_len, c->rx_cap - c->rx_len, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            hub_conn_close(hub, c);
            return;
        }
        if (n == 0) {
            hub_conn_close(hub, c);
            return;
        }
        c->rx_len += (size_t)n;
        c->last_activity_ms = culse_now_mono_ms();
    }

    if (c->state == CONN_ST_HTTP_READING) {
        process_http_request(hub, c);
        if (c->state == CONN_ST_UNUSED) return;
    }

    if (c->state == CONN_ST_WS_AGENT || c->state == CONN_ST_WS_LIVE) {
        while (c->rx_len > 0U && (c->state == CONN_ST_WS_AGENT || c->state == CONN_ST_WS_LIVE)) {
            culse_ws_frame_t wf;
            culse_ws_dec_status_t st = culse_ws_decode_frame(c->rx, c->rx_len, true, &wf);
            if (st == CULSE_WS_DEC_NEED_MORE) break;
            if (st == CULSE_WS_DEC_ERR || !wf.fin || wf.opcode == CULSE_WS_OP_CONT) {
                hub_conn_close(hub, c);
                return;
            }
            culse_ws_unmask(c->rx + wf.header_len, wf.payload_len, wf.mask_key);
            const uint8_t *pl = c->rx + wf.header_len;

            if (wf.opcode == CULSE_WS_OP_PING) {
                (void)conn_send_ws(hub, c, CULSE_WS_OP_PONG, pl, wf.payload_len);
            } else if (wf.opcode == CULSE_WS_OP_CLOSE) {
                /* An agent that says goodbye has left just as much as one whose connection dropped */
                agent_conn_gone(hub, c);
                (void)conn_send_ws(hub, c, CULSE_WS_OP_CLOSE, NULL, 0U);
                hub_conn_transition(hub, c, CONN_ST_WS_CLOSING);
            } else if (c->state == CONN_ST_WS_AGENT && wf.opcode == CULSE_WS_OP_BINARY) {
                handle_agent_binary(hub, c, pl, wf.payload_len);
            }
            if (c->state == CONN_ST_UNUSED) return;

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
                hub_conn_close(hub, c);
                return;
            }
            c->tx_off += (size_t)n;
            c->last_activity_ms = culse_now_mono_ms();
        }
        c->tx_off = 0U;
        c->tx_len = 0U;

        if (c->state == CONN_ST_HTTP_STREAMING && c->stream_fd >= 0) {
            size_t want = (c->stream_rem > (uint64_t)CULSE_STREAM_CHUNK)
                ? CULSE_STREAM_CHUNK : (size_t)c->stream_rem;
            if (!conn_ensure_tx(c, want)) {
                hub_conn_close(hub, c);
                return;
            }
            ssize_t r;
            do {
                r = read(c->stream_fd, c->tx, want);
            } while (r < 0 && errno == EINTR);
            if (r < 0) {
                hub_conn_close(hub, c);
                return;
            }
            if (r == 0) {
                close(c->stream_fd);
                c->stream_fd = -1;
                c->stream_rem = 0ULL;
                c->state = CONN_ST_HTTP_DRAINING;
            } else {
                c->tx_len = (size_t)r;
                c->stream_rem -= (uint64_t)r;
                if (c->stream_rem == 0ULL) {
                    close(c->stream_fd);
                    c->stream_fd = -1;
                    c->state = CONN_ST_HTTP_DRAINING;
                }
                continue;
            }
        }
        break;
    }
    if (c->tx_off >= c->tx_len &&
        (c->state == CONN_ST_HTTP_DRAINING || c->state == CONN_ST_WS_CLOSING)) {
        hub_conn_close(hub, c);
        return;
    }
    /* Release transient TX buffer once drained so idle WS connections hold 0 TX bytes. */
    if (c->tx_off >= c->tx_len && c->state != CONN_ST_HTTP_STREAMING && c->tx != NULL) {
        free(c->tx);
        c->tx = NULL;
        c->tx_cap = 0U;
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

        char peer[64] = "";
        if (ss.ss_family == AF_INET) {
            const struct sockaddr_in *s4 = (const struct sockaddr_in *)&ss;
            (void)inet_ntop(AF_INET, &s4->sin_addr, peer, sizeof(peer));
        } else if (ss.ss_family == AF_INET6) {
            const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)&ss;
            (void)inet_ntop(AF_INET6, &s6->sin6_addr, peer, sizeof(peer));
        }

        /* One pass: a free slot, how many are in use, how many non-agent ones this peer holds */
        hub_conn_t *slot = NULL;
        size_t used = 0, from_peer = 0;
        bool limit_peer = !hub_peer_is_loopback(peer);
        for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
            const hub_conn_t *o = &hub->conns[i];
            if (o->state == CONN_ST_UNUSED) {
                if (slot == NULL) slot = &hub->conns[i];
                continue;
            }
            used++;
            if (limit_peer && o->state != CONN_ST_WS_AGENT && strcmp(o->peer_ip, peer) == 0) from_peer++;
        }
        if (slot == NULL || from_peer >= CONN_PER_PEER_MAX) {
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
        slot->state = CONN_ST_HTTP_READING;
        slot->last_activity_ms = culse_now_mono_ms();
        slot->accepted_ms = slot->last_activity_ms;
        slot->reserved = (CULSE_MAX_CONNS - used) <= CONN_AGENT_RESERVE;
        memcpy(slot->peer_ip, peer, sizeof(slot->peer_ip));

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        hub->conn_gen[slot - hub->conns]++;
        ev.data.u64 = hub_conn_key(hub, slot);
        if (epoll_ctl(hub->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            hub_conn_close(hub, slot);
        } else {
            slot->epoll_mask = EPOLLIN;
        }
    }
}

static uint8_t *encode_live_ws_frame(const char *json, size_t *out_len) {
    *out_len = 0U;
    if (json == NULL) return NULL;
    size_t jlen = strlen(json);
    if (jlen > CULSE_MAX_LIVE_FRAME_BYTES) return NULL;
    uint8_t *frame = malloc(CULSE_WS_MAX_HDR_BYTES + jlen);
    if (frame == NULL) return NULL;
    if (culse_ws_encode_frame_ex(CULSE_WS_OP_TEXT, true, false,
                                 (const uint8_t *)json, jlen, CULSE_MAX_LIVE_FRAME_BYTES,
                                 frame, CULSE_WS_MAX_HDR_BYTES + jlen, out_len) != CULSE_OK) {
        free(frame);
        return NULL;
    }
    return frame;
}

static void broadcast_live_ws(culse_hub_t *hub) {
    bool has_guest = false, has_admin = false;
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        if (hub->conns[i].state == CONN_ST_WS_LIVE) {
            if (hub->conns[i].is_admin) has_admin = true;
            else has_guest = true;
        }
    }
    if (!has_guest && !has_admin) return;

    char *guest_json = has_guest ? culse_proj_state_json_ex(hub, false, false) : NULL;
    char *admin_json = has_admin ? culse_proj_state_json_ex(hub, true, false) : NULL;

    size_t guest_flen = 0U, admin_flen = 0U;
    uint8_t *guest_frame = encode_live_ws_frame(guest_json, &guest_flen);
    uint8_t *admin_frame = encode_live_ws_frame(admin_json, &admin_flen);
    free(guest_json);
    free(admin_json);

    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub_conn_t *c = &hub->conns[i];
        if (c->state != CONN_ST_WS_LIVE) continue;
        /* Skip slow/backpressured viewers that still have an unsent snapshot queued */
        if (c->tx_len > c->tx_off) continue;
        const uint8_t *frame = c->is_admin ? admin_frame : guest_frame;
        size_t flen = c->is_admin ? admin_flen : guest_flen;
        if (frame != NULL && flen > 0U) {
            if (!hub_conn_queue_tx(hub, c, frame, flen)) {
                hub_conn_close(hub, c);
            }
        }
    }

    free(guest_frame);
    free(admin_frame);
}

/* More than limit_ms passed from since_ms to now_ms; a since_ms after now_ms is not "long ago" */
static bool older_than(uint64_t now_ms, uint64_t since_ms, uint64_t limit_ms) {
    return now_ms > since_ms && now_ms - since_ms > limit_ms;
}

static void periodic_housekeeping(culse_hub_t *hub) {
    uint64_t now_ms = culse_now_mono_ms();
    int64_t now_utc = culse_now_utc_sec();

    hub_poll_mmdb_download(hub);
    hub_poll_alert_test(hub);
    hub_poll_backup(hub);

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

    /* Aligned with Agent 2000ms report cadence to eliminate 1.5s vs 2.0s duplicate-sample aliasing. */
    if (now_ms - hub->last_broadcast_ms >= 2000ULL) {
        hub->last_broadcast_ms = now_ms;
        broadcast_live_ws(hub);
    }

    if (now_ms - hub->last_flush_ms >= 60000ULL) {
        flush_soon(hub);
    }

    if (now_utc - hub->last_rollup_utc >= 3600LL && hub->storage != NULL) {
        bool more = false;
        hub->last_rollup_utc = now_utc;
        if (culse_storage_rollup_step(hub->storage, now_utc, &more) == CULSE_OK) {
            hub_refresh_sqlite_bytes(hub);
        }
        if (more) hub->last_rollup_utc = now_utc - 3600LL; /* a backlog takes one step per tick */
    }

    /* Check offline grace alerts using monotonic elapsed time */
    if (hub->cfg.offline_grace_sec > 0U) {
        uint64_t grace_ms = (uint64_t)hub->cfg.offline_grace_sec * 1000ULL;
        for (size_t i = 0; i < hub->live_count; i++) {
            culse_node_live_t *lv = &hub->live[i];
            if (lv->presence == CULSE_NODE_OFFLINE_GRACE &&
                (now_ms - lv->offline_since_ms) >= grace_ms + lv->grace_extra_ms) {
                const culse_node_cfg_t *nc = hub_find_node_cfg(hub, lv->node_id);
                char msg[256];
                (void)snprintf(msg, sizeof(msg), "[culse] Node offline: %s (%s)",
                               nc ? nc->name : lv->node_id, lv->node_id);
                culse_alert_cfg_t ac = hub_build_alert_cfg(hub);
                /* Alerted once the alert is queued; while the queue is full the node stays due */
                if (culse_alert_dispatch_async(&ac, "node_offline", lv->node_id, msg)) {
                    node_set_presence(lv, CULSE_NODE_OFFLINE_ALERTED, 0ULL);
                }
                culse_wipe(&ac, sizeof(ac));
            }
        }
    }

    /*
     * Drop requests not complete in time, stale agents and idle HTTP/closing connections, at 4 Hz.
     * now_ms was read at the start of this tick: a connection that sent something since (a backup
     * answer started above) is newer than it, which is not idle.
     */
    if (now_ms - hub->last_sweep_ms >= 250ULL) {
        hub->last_sweep_ms = now_ms;
        for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
            hub_conn_t *c = &hub->conns[i];
            uint64_t head_ms = c->reserved ? CONN_RESERVE_HEAD_MS : CONN_HEAD_DEADLINE_MS;
            if (c->state == CONN_ST_HTTP_READING && !c->deferred && older_than(now_ms, c->accepted_ms, head_ms)) {
                hub_conn_close(hub, c);
            } else if ((c->state == CONN_ST_HTTP_READING || c->state == CONN_ST_HTTP_DRAINING ||
                        c->state == CONN_ST_HTTP_STREAMING || c->state == CONN_ST_WS_CLOSING) &&
                       older_than(now_ms, c->last_activity_ms, CONN_IDLE_MS)) {
                hub_conn_close(hub, c);
            } else if (c->state == CONN_ST_WS_AGENT && older_than(now_ms, c->last_activity_ms, CONN_AGENT_IDLE_MS)) {
                hub_conn_close(hub, c);
            }
        }
    }
}

/*
 * A node the hub has heard from before starts in its offline grace, with extra time for its agent to
 * notice the new hub and reconnect: a node that went down while the hub was down is still reported.
 * A node never heard from stays NEVER_SEEN and is never reported.
 */
static void on_stored_last_seen(const char *node_id, int64_t last_seen, void *ud) {
    culse_node_live_t *lv = culse_hub_find_live((culse_hub_t *)ud, node_id, false);
    if (lv == NULL) return;
    lv->last_seen_utc = last_seen;
    node_set_presence(lv, CULSE_NODE_OFFLINE_GRACE, culse_now_mono_ms());
    lv->grace_extra_ms = CULSE_START_GRACE_EXTRA_MS;
}

culse_err_t culse_hub_create(const char *config_path, culse_hub_t **out_hub) {
    if (config_path == NULL || out_hub == NULL) return CULSE_ERR_INVAL;
    *out_hub = NULL;

    culse_hub_t *hub = calloc(1U, sizeof(*hub));
    if (hub == NULL) return CULSE_ERR_NOMEM;
    hub->listen_fd = -1;
    hub->epfd = -1;
    hub->kdf_used_tick = UINT64_MAX;
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub->conns[i].fd = -1;
        hub->conns[i].stream_fd = -1;
    }
    for (size_t i = 0; i < CULSE_MAX_NODES; i++) {
        hub->cfg_live_idx[i] = -1;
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
            culse_strlcpy_clean(hub->auth.admin_user, sizeof(hub->auth.admin_user), env_user);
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
    clean_loaded_text(&hub->cfg);

    load_node_tokens(hub);
    hub_refresh_sqlite_bytes(hub);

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
    /*
     * The hourly rollup keeps its rhythm across restarts: one that is overdue runs at once. A database
     * that has never had one (or a clock that went back) starts the hour from now.
     */
    int64_t start_utc = culse_now_utc_sec();
    hub->last_rollup_utc = culse_storage_last_rollup_utc(hub->storage);
    if (hub->last_rollup_utc <= 0 || hub->last_rollup_utc > start_utc) hub->last_rollup_utc = start_utc;

    /* Preload traffic ledgers for configured nodes */
    for (size_t i = 0; i < hub->cfg.node_count; i++) {
        (void)culse_hub_find_live(hub, hub->cfg.nodes[i].id, true);
    }
    rebuild_cfg_live_index(hub);
    if (hub->storage != NULL) (void)culse_storage_last_seen_each(hub->storage, on_stored_last_seen, hub);

    *out_hub = hub;
    return CULSE_OK;
}

void culse_hub_destroy(culse_hub_t *hub) {
    if (hub == NULL) return;
    (void)culse_hub_flush_now(hub);
    for (size_t i = 0; i < CULSE_MAX_CONNS; i++) {
        hub_conn_close(hub, &hub->conns[i]);
    }
    if (hub->listen_fd >= 0) close(hub->listen_fd);
    if (hub->epfd >= 0) close(hub->epfd);
    /* A transfer still in flight is told to stop and cleans up after itself; nothing waits for it */
    culse_fetch_release(hub->mmdb_fetch);
    hub->mmdb_fetch = NULL;
    culse_alert_test_release(hub->alert_test);
    hub->alert_test = NULL;
    hist_cache_drop(hub, NULL);
    culse_storage_backup_release(hub->backup_job); /* an unfinished copy is stopped and removed by its worker */
    hub->backup_job = NULL;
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
    ev.data.u64 = 0ULL; /* the listening socket; connections are slot index + 1 */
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
        hub->loop_tick++;
        bool waiting = run_deferred_requests(hub);
        int n = epoll_wait(hub->epfd, events, 32, waiting ? 0 : 200);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].data.u64 == 0ULL) {
                accept_clients(hub);
                continue;
            }
            hub_conn_t *c = hub_conn_from_key(hub, events[i].data.u64);
            if (c == NULL) continue; /* closed, or its slot already serves a newer connection */
            if ((events[i].events & (EPOLLERR | EPOLLHUP)) != 0 && (events[i].events & EPOLLIN) == 0) {
                hub_conn_close(hub, c);
                continue;
            }
            if ((events[i].events & EPOLLIN) != 0) {
                on_conn_readable(hub, c);
            }
            if (c->state != CONN_ST_UNUSED && (events[i].events & EPOLLOUT) != 0) {
                on_conn_writable(hub, c);
            }
        }
        periodic_housekeeping(hub);
    }
    (void)culse_hub_flush_now(hub);
}
