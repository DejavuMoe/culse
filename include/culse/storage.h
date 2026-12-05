#ifndef CULSE_STORAGE_H
#define CULSE_STORAGE_H

#include "culse/common.h"
#include "culse/config.h"
#include "culse/wire.h"

typedef struct culse_storage culse_storage_t;

typedef struct {
    char                node_id[32];
    int64_t             ts;
    culse_msg_metrics_t m;
} culse_metric_row_t;

typedef struct {
    char     node_id[32];
    uint16_t target_id;
    int64_t  ts;
    uint32_t rtt_us;
    uint8_t  ok;
} culse_ping_row_t;

typedef struct {
    int64_t  ts;
    uint16_t cpu_avg, cpu_min, cpu_max;
    uint8_t  mem_avg, mem_min, mem_max;
    uint8_t  zram_avg, swap_avg;
    uint64_t rx_avg, rx_max;
    uint64_t tx_avg, tx_max;
} culse_hist_point_t;

typedef struct {
    int64_t  ts;
    uint16_t target_id;
    uint32_t rtt_avg_us;
    uint32_t rtt_min_us;
    uint32_t rtt_max_us;
    uint16_t loss_permille;
} culse_ping_point_t;

typedef struct {
    char     node_id[32];
    int64_t  cycle_key;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t last_raw_rx;
    uint64_t last_raw_tx;
    char     boot_id[48];
    uint64_t iface_hash;
    uint8_t  alerted_pct;
} culse_traffic_ledger_t;

culse_err_t culse_storage_open(const char *db_path, culse_storage_t **out_db);
void culse_storage_close(culse_storage_t *db);

/* Batch commit buffered metrics, ping samples, and traffic ledgers in ONE WAL transaction */
culse_err_t culse_storage_flush_batch(culse_storage_t *db,
                                      const culse_metric_row_t *metrics, size_t metric_cnt,
                                      const culse_ping_row_t *pings, size_t ping_cnt,
                                      const culse_traffic_ledger_t *ledgers, size_t ledger_cnt);

/* Roll up 1m -> 10m & 1h and enforce 7d / 30d / 366d retention */
culse_err_t culse_storage_rollup_and_prune(culse_storage_t *db, int64_t now_utc);

/* Load existing traffic ledger row for a node (returns false if none) */
bool culse_storage_load_ledger(culse_storage_t *db, const char *node_id, culse_traffic_ledger_t *out);

/* Update in-memory ledger safely across cycle resets, reboots, and interface changes */
void culse_ledger_apply_sample(culse_traffic_ledger_t *ledger,
                               int64_t now_utc, uint8_t reset_day,
                               const char *boot_id, uint64_t iface_hash,
                               uint64_t raw_rx, uint64_t raw_tx);

uint64_t culse_ledger_billed_bytes(const culse_traffic_ledger_t *ledger, culse_billing_mode_t mode);

/* Query time-series metrics for range ("1h","24h","7d","30d","1y") */
culse_err_t culse_storage_query_metrics(culse_storage_t *db, const char *node_id,
                                        const char *range, int64_t now_utc,
                                        bool fine_grained,
                                        culse_hist_point_t *out_pts, size_t cap, size_t *out_cnt);

/* Query TCPing history */
culse_err_t culse_storage_query_ping(culse_storage_t *db, const char *node_id,
                                     const char *range, int64_t now_utc,
                                     culse_ping_point_t *out_pts, size_t cap, size_t *out_cnt);

/* Consistent hot backup via SQLite VACUUM INTO */
culse_err_t culse_storage_backup(culse_storage_t *db, const char *dest_path);

/* Database file size in bytes (main + WAL) */
uint64_t culse_storage_disk_bytes(const culse_storage_t *db);

#endif /* CULSE_STORAGE_H */
