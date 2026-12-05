#ifndef CULSE_HUB_H
#define CULSE_HUB_H

#include "culse/alerts.h"
#include "culse/auth.h"
#include "culse/common.h"
#include "culse/config.h"
#include "culse/geoip.h"
#include "culse/storage.h"
#include "culse/wire.h"

#include <signal.h>

#define CULSE_FLUSH_METRICS_CAP 1024U
#define CULSE_FLUSH_PINGS_CAP   1024U
#define CULSE_MAX_CONNS         128U

typedef struct {
    char                   node_id[32];
    bool                   online;
    int64_t                last_seen_utc;
    int64_t                disconnected_at;
    char                   peer_ip[64];
    culse_msg_hello_t      hello;
    culse_msg_metrics_t    metrics;
    bool                   has_hello;
    bool                   has_metrics;
    culse_ping_sample_t    pings[CULSE_MAX_PING_TARGETS];
    uint8_t                ping_count;
    culse_geo_result_t     geo;
    culse_traffic_ledger_t ledger;
    bool                   ledger_dirty;
    bool                   offline_alerted;
} culse_node_live_t;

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
culse_err_t culse_hub_flush_now(culse_hub_t *hub);

/* Server-side allowlist JSON projections (caller frees returned string) */
char *culse_proj_state_json(culse_hub_t *hub, bool is_admin);
char *culse_proj_history_json(culse_hub_t *hub, const char *node_id,
                              const char *range, bool is_admin, culse_err_t *out_err);

#endif /* CULSE_HUB_H */
