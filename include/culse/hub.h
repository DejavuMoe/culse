#ifndef CULSE_HUB_H
#define CULSE_HUB_H

#include "culse/alerts.h"
#include "culse/auth.h"
#include "culse/common.h"
#include "culse/config.h"
#include "culse/fetch.h"
#include "culse/geoip.h"
#include "culse/storage.h"
#include "culse/wire.h"

#include <signal.h>

#define CULSE_FLUSH_METRICS_CAP 512U
#define CULSE_FLUSH_PINGS_CAP   1024U
#define CULSE_MAX_CONNS         384U
#define CULSE_PING_HIST_CAP     24U
/* After a hub start, agents get this long on top of offline_grace_sec to reconnect */
#define CULSE_START_GRACE_EXTRA_MS 60000U

typedef struct {
    uint16_t target_id;
    uint8_t  len;
    uint8_t  head;                          /* index of oldest entry in ring */
    int64_t  last_ts_min;                   /* 1-minute bucket (ts / 60) * 60 of newest entry */
    int32_t  rtt_ms[CULSE_PING_HIST_CAP];   /* rounded ms >= 0, or -1 for timeout/loss */
} culse_ping_hist_t;

typedef enum {
    CULSE_NODE_NEVER_SEEN = 0,
    CULSE_NODE_ONLINE,
    CULSE_NODE_OFFLINE_GRACE,
    CULSE_NODE_OFFLINE_ALERTED
} culse_node_presence_t;

typedef struct {
    char                   node_id[32];
    culse_node_presence_t  presence;
    uint64_t               offline_since_ms;
    uint32_t               grace_extra_ms;  /* added to the offline grace (agents reconnecting after a hub start) */
    char                   peer_ip[64];
    char                   ip4[16];   /* best known IPv4: public peer address, else agent-reported */
    char                   ip6[46];   /* best known IPv6, same rule */
    culse_msg_hello_t      hello;
    culse_msg_metrics_t    metrics;
    bool                   has_hello;
    bool                   has_metrics;
    culse_ping_sample_t    pings[CULSE_MAX_PING_TARGETS];
    uint8_t                ping_count;
    culse_ping_hist_t      ping_hist[CULSE_MAX_PING_TARGETS];
    uint8_t                ping_hist_count;
    culse_traffic_ledger_t ledger;
    bool                   ledger_dirty;
    char                   expiry_alerted_date[16]; /* expires_at value already alerted on */
    int64_t                last_seen_utc;   /* last frame from its agent (unix s), kept across restarts; 0 = never */
    bool                   last_seen_dirty; /* newer than what the database holds */
} culse_node_live_t;

static inline bool culse_node_is_online(const culse_node_live_t *lv) {
    return lv != NULL && lv->presence == CULSE_NODE_ONLINE;
}

typedef struct culse_hub culse_hub_t;

/* Embedded static asset lookup (provided by assets_stub.c or generated embed_assets.c) */
typedef struct {
    const char    *path;
    const char    *content_type;
    const uint8_t *data;
    size_t         len;
    bool           gzipped;
} culse_asset_t;

const culse_asset_t *culse_asset_find(const char *path);

/* Hub lifecycle */
culse_err_t culse_hub_create(const char *config_path, culse_hub_t **out_hub);
void culse_hub_destroy(culse_hub_t *hub);
culse_err_t culse_hub_listen(culse_hub_t *hub, const char *addr_override, uint16_t port_override);
uint16_t culse_hub_port(const culse_hub_t *hub);
void culse_hub_run(culse_hub_t *hub, volatile sig_atomic_t *stop_flag);

/* Direct accessors for tests & projection */
culse_config_t  *culse_hub_config(culse_hub_t *hub);
culse_auth_t    *culse_hub_auth(culse_hub_t *hub);
culse_storage_t *culse_hub_storage(culse_hub_t *hub);
culse_geoip_t   *culse_hub_geoip(culse_hub_t *hub);
culse_node_live_t *culse_hub_find_live(culse_hub_t *hub, const char *node_id, bool create);
culse_node_live_t *culse_hub_live_for_cfg_idx(culse_hub_t *hub, size_t cfg_idx);
uint64_t           culse_hub_sqlite_bytes(const culse_hub_t *hub);
/*
 * Writes the buffered history and traffic ledgers now. A failure keeps the buffers; the automatic
 * flushes (full buffers, the minute tick) then retry after 1, 2, 4 ... 60 s instead of on every frame.
 */
culse_err_t culse_hub_flush_now(culse_hub_t *hub);
/* Failed flushes in a row (0 after a success). */
uint32_t    culse_hub_flush_failures(const culse_hub_t *hub);

/*
 * Rolls a lapsed expires_at forward by the node's payment cycle for every node that has auto_renew
 * on, a renewing cycle and an agent connected right now. `today` is a UTC YYYY-MM-DD date. Each
 * moved date is written to the database before it is adopted, so a failed write is retried on the
 * next tick. Returns how many nodes changed. The run loop calls this about once a minute.
 */
size_t culse_hub_auto_renew(culse_hub_t *hub, const char *today);
/*
 * Dispatches one expiry reminder per node whose expires_at is within [0, expiry_warn_days] days
 * of `today` (YYYY-MM-DD, UTC). Returns how many reminders were queued.
 */
size_t culse_hub_check_expiry_alerts(culse_hub_t *hub, const char *today);

/* Directory that holds the SQLite database; the only place a downloaded .mmdb is written to. */
void culse_hub_data_dir(const culse_hub_t *hub, char *out, size_t cap);
/* The one place the GeoIP database is read from: <data_dir>/geoip.mmdb. */
void culse_hub_mmdb_path(const culse_hub_t *hub, char *out, size_t cap);
/* Progress of the admin-requested .mmdb download; reads "running" until the hub has adopted the file. */
void culse_hub_mmdb_dl_status(culse_hub_t *hub, culse_fetch_status_t *out);
/* Outcome of the last test message (POST /api/admin/alerts/test); idle until one is sent after a start. */
void culse_hub_alert_test_status(culse_hub_t *hub, culse_alert_test_status_t *out);

/* Server-side allowlist JSON projections (caller frees returned string) */
char *culse_proj_state_json_ex(culse_hub_t *hub, bool is_admin, bool include_ping_hist);
char *culse_proj_state_json(culse_hub_t *hub, bool is_admin);
/*
 * Same ranges and resolution for guests and admins. NULL with *out_err = CULSE_ERR_INVAL for an
 * unknown range, CULSE_ERR_AUTH for a node that does not exist or is hidden from this caller.
 */
char *culse_proj_history_json(culse_hub_t *hub, const char *node_id,
                              const char *range, bool is_admin, culse_err_t *out_err);
/* The checks culse_proj_history_json makes before it reads anything: CULSE_OK, CULSE_ERR_INVAL or CULSE_ERR_AUTH */
culse_err_t culse_proj_history_check(culse_hub_t *hub, const char *node_id, const char *range, bool is_admin);

#endif /* CULSE_HUB_H */
