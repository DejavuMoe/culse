#ifndef CULSE_CONFIG_H
#define CULSE_CONFIG_H

#include "culse/common.h"
#include "culse/version.h"

#define CULSE_MAX_NODES 256U

typedef enum {
    CULSE_THEME_GREEN = 0,
    CULSE_THEME_CYAN  = 1,
    CULSE_THEME_AMBER = 2
} culse_theme_t;

typedef enum {
    CULSE_GEOIP_MANUAL = 0,
    CULSE_GEOIP_MMDB   = 1
} culse_geoip_mode_t;

typedef enum {
    CULSE_BILL_BOTH     = 0, /* rx + tx */
    CULSE_BILL_OUTBOUND = 1, /* tx only */
    CULSE_BILL_MAX      = 2  /* max(rx, tx) */
} culse_billing_mode_t;

typedef struct {
    uint16_t id;
    char     name[48];
    char     host[128];
    uint16_t port;
    uint16_t interval_sec;
    bool     enabled;
} culse_ping_cfg_t;

typedef struct {
    char                 id[32];
    char                 name[64];
    char                 group[32];
    char                 region[8];       /* ISO 3166-1 alpha-2, empty => MMDB */
    double               lat;
    double               lon;
    bool                 has_coords;
    bool                 hidden;
    culse_billing_mode_t billing_mode;
    uint64_t             traffic_quota_gb;
    uint8_t              reset_day;       /* 1..28 */
    char                 price[32];
    char                 expires_at[16];  /* YYYY-MM-DD */
    char                 public_remark[128];
    char                 private_remark[128];
} culse_node_cfg_t;

typedef struct {
    /* [hub] */
    char               listen_addr[64];
    uint16_t           listen_port;
    char               site_title[64];
    culse_theme_t      theme;
    bool               globe_default_open;
    char               sqlite_path[256];
    char               secrets_file[256];

    /* [geoip] */
    culse_geoip_mode_t geoip_mode;
    char               mmdb_path[256];

    /* [alerts] */
    uint32_t           offline_grace_sec;
    uint8_t            traffic_warn_pct;
    uint16_t           expiry_warn_days;
    char               telegram_chat_id[64];
    char               webhook_url[256];

    /* [ping.<id>] */
    size_t             ping_count;
    culse_ping_cfg_t   pings[CULSE_MAX_PING_TARGETS];

    /* [node.<id>] */
    size_t             node_count;
    culse_node_cfg_t   nodes[CULSE_MAX_NODES];
} culse_config_t;

void culse_config_init_defaults(culse_config_t *cfg);
culse_err_t culse_config_load(const char *path, culse_config_t *cfg);
culse_err_t culse_config_save_atomic(const char *path, const culse_config_t *cfg);

const char *culse_theme_to_str(culse_theme_t t);
const char *culse_billing_mode_to_str(culse_billing_mode_t m);

#endif /* CULSE_CONFIG_H */
