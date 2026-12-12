#ifndef CULSE_HUB_INTERNAL_H
#define CULSE_HUB_INTERNAL_H

/*
 * Shared by the hub's own source files, not part of its API: server.c (connections, the event loop,
 * agent and live sessions, housekeeping), http_routes.c (the route table, request helpers and the
 * public routes) and http_admin.c (the back-office routes). Everything runs on the loop thread.
 */

#include "culse/hub.h"
#include "culse/http.h"

#include "yyjson.h"

#define CULSE_MMDB_FILE_NAME  "geoip.mmdb"
#define CULSE_HTTP_MAX_BODY   32768U
#define CULSE_CONN_RX_INIT    8192U
#define CULSE_CONN_RX_CAP     (CULSE_MAX_FRAME_BYTES + 2048U)
#define CULSE_CONN_TX_CAP     (CULSE_MAX_LIVE_FRAME_BYTES + 4096U)
#define CULSE_STREAM_CHUNK    (64U * 1024U)

/*
 * Connection budget: CULSE_MAX_CONNS (hub.h) slots in all, shared by browsers, scripts and agents.
 *
 * CONN_AGENT_RESERVE   Slots kept for agents. Once only this many are free, a new connection may
 *                      only be a /ws/agent upgrade with a valid token (anything else: 503 busy),
 *                      and it has CONN_RESERVE_HEAD_MS to send it. Agents keep reporting while
 *                      browsers or a flood hold the rest.
 * CONN_HEAD_DEADLINE_MS  Total time from accept to a complete request (head and body). A client
 *                      that trickles bytes no longer keeps a slot by staying just short of idle.
 * CONN_IDLE_MS         Silence allowed while a response drains, streams or a close is sent.
 * CONN_AGENT_IDLE_MS   Silence allowed from an agent (it reports every 2 s, pings every 25 s).
 * CONN_PER_PEER_MAX    Connections from one socket address that are not agents. Not applied to
 *                      loopback: behind a local proxy every visitor arrives from 127.0.0.1.
 * CULSE_MAX_ANON_WS    Live sockets of visitors who are not signed in, in all...
 * CONN_LIVE_PER_CLIENT ...and per visitor address (X-Forwarded-For aware, so it works behind a proxy).
 */
#define CONN_AGENT_RESERVE     64U
#define CONN_HEAD_DEADLINE_MS  10000ULL
#define CONN_RESERVE_HEAD_MS   3000ULL
#define CONN_IDLE_MS           15000ULL
#define CONN_AGENT_IDLE_MS     90000ULL
#define CONN_PER_PEER_MAX      32U
#define CULSE_MAX_ANON_WS      48U
#define CONN_LIVE_PER_CLIENT   8U
/* A monthly traffic quota above 1 PiB is a typo, and it keeps quota_gb << 30 far from wrapping */
#define TRAFFIC_QUOTA_GB_MAX  1048576ULL
/* Longest wait between retries of a history flush that keeps failing */
#define FLUSH_BACKOFF_MAX_MS  60000ULL

typedef enum {
    CONN_ST_UNUSED = 0,
    CONN_ST_HTTP_READING,   /* EPOLLIN; accepts HTTP request head + body */
    CONN_ST_HTTP_DRAINING,  /* EPOLLOUT only; ignores input, closes when tx drains */
    CONN_ST_HTTP_STREAMING, /* EPOLLOUT only; streams stream_fd chunks until EOF, then closes */
    CONN_ST_WS_AGENT,       /* EPOLLIN (+EPOLLOUT if tx); single-frame binary/control */
    CONN_ST_WS_LIVE,        /* EPOLLIN (+EPOLLOUT if tx); server-push JSON snapshots */
    CONN_ST_WS_CLOSING,     /* EPOLLOUT only; drains CLOSE frame then closes */
    CONN_ST_HTTP_WAITING    /* no events; its answer is being made off the loop (a backup) */
} hub_conn_state_t;

typedef enum {
    MMDB_ST_IDLE = 0,
    MMDB_ST_DOWNLOADING,
    MMDB_ST_DONE,
    MMDB_ST_ERROR
} hub_mmdb_state_t;

typedef struct {
    int              fd;
    hub_conn_state_t state;
    uint32_t         epoll_mask;
    bool             is_admin;
    char             peer_ip[64];
    char             node_id[32];
    uint64_t         last_activity_ms;
    uint64_t         accepted_ms;
    bool             reserved;    /* took one of the CONN_AGENT_RESERVE slots: agents only */
    bool             deferred;    /* complete request waiting for the next tick's Argon2 slot */
    char             client_ip[64]; /* visitor address of an anonymous live socket */

    uint8_t         *rx;
    size_t           rx_cap;
    size_t           rx_len;
    uint8_t         *tx;
    size_t           tx_cap;
    size_t           tx_len;
    size_t           tx_off;

    int              stream_fd;   /* >= 0 while in CONN_ST_HTTP_STREAMING */
    uint64_t         stream_rem;
} hub_conn_t;

/* Per-(node_id, minute) in-memory metric accumulator to eliminate 30x SQLite write amplification */
typedef struct {
    char     node_id[32];
    int64_t  ts_min;
    uint32_t samples;
    uint64_t cpu_sum;
    uint64_t mem_sum;
    uint64_t zram_sum;
    uint64_t swap_sum;
    uint64_t load1_sum;
    uint64_t rx_sum;
    uint64_t tx_sum;
    uint64_t tcp_sum;
    uint64_t udp_sum;
} metric_acc_t;

/*
 * A history answer kept for a while: it is the same for every visitor allowed to see the node, and a
 * long range costs the database far more than a repeat costs memory.
 */
#define CULSE_HIST_CACHE_SLOTS 16U
typedef struct {
    char     node_id[32];
    char     range[8];
    uint64_t expires_ms;  /* monotonic; 0 = empty slot */
    char    *json;
} hist_cache_t;

struct culse_hub {
    culse_config_t   cfg;                /* [hub] keys from culse.ini + everything loaded from SQLite */
    culse_auth_t     auth;
    culse_storage_t *storage;
    culse_geoip_t   *geoip;
    uint64_t         cached_sqlite_bytes;

    size_t           live_count;
    culse_node_live_t live[CULSE_MAX_NODES];
    int16_t          cfg_live_idx[CULSE_MAX_NODES];

    metric_acc_t           flush_acc[CULSE_FLUSH_METRICS_CAP];
    size_t                 flush_acc_cnt;
    culse_metric_row_t     flush_rows[CULSE_FLUSH_METRICS_CAP];
    culse_ping_row_t       flush_pings[CULSE_FLUSH_PINGS_CAP];
    size_t                 flush_ping_cnt;
    culse_traffic_ledger_t flush_ledgers[CULSE_MAX_NODES];
    size_t                 flush_ledger_idx[CULSE_MAX_NODES];
    culse_node_seen_t      flush_seen[CULSE_MAX_NODES];
    size_t                 flush_seen_idx[CULSE_MAX_NODES];

    int              listen_fd;
    uint16_t         bound_port;
    int              epfd;
    hub_conn_t       conns[CULSE_MAX_CONNS];
    uint32_t         conn_gen[CULSE_MAX_CONNS]; /* bumped each time a slot takes a new connection */
    uint32_t         wire_seq;
    uint32_t         backup_seq;
    culse_backup_job_t *backup_job;     /* the backup being made, one at a time */
    uint64_t         backup_conn_key;   /* the connection waiting for it (hub_conn_key) */

    uint64_t         last_broadcast_ms;
    uint64_t         last_flush_ms;
    uint32_t         flush_failures;    /* history flushes that failed in a row */
    uint64_t         flush_retry_at_ms; /* no automatic flush before this while they fail */
    int64_t          last_rollup_utc;
    uint64_t         last_renew_ms;
    uint64_t         last_sweep_ms;

    uint64_t         loop_tick;      /* event-loop iterations */
    uint64_t         kdf_used_tick;  /* the tick that last ran an Argon2 verification */
    size_t           defer_cursor;   /* where the next scan for deferred requests starts */

    hub_mmdb_state_t     mmdb_state;
    culse_fetch_t       *mmdb_fetch;   /* active worker while MMDB_ST_DOWNLOADING */
    culse_fetch_status_t mmdb_last_st; /* terminal status snapshot once DONE/ERROR */

    culse_alert_test_t       *alert_test;      /* the test message being sent, until its outcome is taken */
    culse_alert_test_status_t alert_test_last; /* outcome of the last test; idle until one ran */
    hist_cache_t     hist_cache[CULSE_HIST_CACHE_SLOTS];
};

/* Length of a generated node id */
#define NODE_ID_GEN_LEN 6U

/* What a route handler gets besides the hub and the connection */
typedef struct {
    const culse_http_req_t *req;
    const char             *body;
    size_t                  body_len;
    bool                    is_admin; /* false until the route table reaches the routes that ask */
} hub_http_ctx_t;

/* server.c */
void hub_send_http(culse_hub_t *hub, hub_conn_t *c,
                   int status, const char *status_text,
                   const char *content_type,
                   const char *extra_headers,
                   const uint8_t *body, size_t body_len);
void hub_send_json(culse_hub_t *hub, hub_conn_t *c, int status, const char *st_text,
                   const char *extra_headers, const char *json);
uint64_t hub_conn_key(const culse_hub_t *hub, const hub_conn_t *c);
hub_conn_t *hub_conn_from_key(culse_hub_t *hub, uint64_t key);
void hub_conn_transition(culse_hub_t *hub, hub_conn_t *c, hub_conn_state_t next);
void hub_conn_close_ex(culse_hub_t *hub, hub_conn_t *c, bool notify_disconnect);
void hub_conn_close(culse_hub_t *hub, hub_conn_t *c);
bool hub_conn_queue_tx(culse_hub_t *hub, hub_conn_t *c, const uint8_t *data, size_t len);
void hub_refresh_sqlite_bytes(culse_hub_t *hub);
bool hub_node_id_valid(const char *id);
culse_node_cfg_t *hub_find_node_cfg(culse_hub_t *hub, const char *node_id);
bool hub_gen_node_id(culse_hub_t *hub, char out[NODE_ID_GEN_LEN + 1U]);
bool hub_store_node(culse_hub_t *hub, const culse_node_cfg_t *nd, const uint8_t *token_hash);
bool hub_store_settings(culse_hub_t *hub);
bool hub_store_pings(culse_hub_t *hub);
const char *hub_hist_cache_get(culse_hub_t *hub, const char *node_id, const char *range, uint64_t now_ms);
void hub_hist_cache_put(culse_hub_t *hub, const char *node_id, const char *range, char *json, uint64_t now_ms);
void hub_forget_node(culse_hub_t *hub, const char *node_id);
void hub_forget_unknown_ping_samples(culse_hub_t *hub);
void hub_push_ping_config_all(culse_hub_t *hub);
culse_alert_cfg_t hub_build_alert_cfg(const culse_hub_t *hub);
void hub_poll_mmdb_download(culse_hub_t *hub);
bool hub_peer_is_loopback(const char *ip);
void hub_ws_upgrade_agent(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req);
void hub_ws_upgrade_live(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req);

/* http_routes.c */
void hub_http_dispatch(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req,
                       const char *body, size_t body_len);
void hub_req_client_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap);
void hub_req_agent_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap);
bool hub_req_is_admin(culse_hub_t *hub, const culse_http_req_t *req);
yyjson_doc *hub_read_json(const char *body, size_t body_len);
bool hub_kdf_defer(culse_hub_t *hub, hub_conn_t *c);
void hub_kdf_note(culse_hub_t *hub, uint64_t runs_before);

/* http_admin.c: the routes under /api/admin/, and the jobs they start */
void hub_admin_node_save(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_node_traffic(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_node_token(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_node_delete(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_settings(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_geoip_download(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_pings(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_alert_test(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_admin_backup(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);
void hub_poll_backup(culse_hub_t *hub);
void hub_poll_alert_test(culse_hub_t *hub);

#endif /* CULSE_HUB_INTERNAL_H */
