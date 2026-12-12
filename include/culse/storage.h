#ifndef CULSE_STORAGE_H
#define CULSE_STORAGE_H

#include "culse/common.h"
#include "culse/config.h"
#include "culse/wire.h"

typedef struct culse_storage culse_storage_t;

typedef struct {
    char     node_id[32];
    int64_t  ts;
    uint16_t cpu_permille;
    uint8_t  mem_pct;
    uint8_t  zram_pct;
    uint8_t  swap_pct;
    uint16_t load1_x100;
    uint32_t tcp_conns;
    uint32_t udp_conns;
    uint64_t rx_bps;
    uint64_t tx_bps;
    uint32_t samples;    /* agent samples the means above cover; 0 counts as 1 */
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
    uint64_t total_rx;   /* lifetime counters: same deltas as the cycle pair, never reset by a rollover */
    uint64_t total_tx;
} culse_traffic_ledger_t;

/* The schema this build writes, kept in the file as PRAGMA user_version */
#define CULSE_STORAGE_SCHEMA_VERSION 5

/*
 * A database file the hub creates gets mode 0600: it holds private remarks and webhook URLs. An
 * older schema is upgraded in place; a newer one (written by a later release) is refused with
 * CULSE_ERR_PROTO and left untouched.
 */
culse_err_t culse_storage_open(const char *db_path, culse_storage_t **out_db);
void culse_storage_close(culse_storage_t *db);

/*
 * Configuration tables: `settings` (site, GeoIP link, alert thresholds), `ping_targets` and `nodes`.
 * Every save below is one synchronous transaction of its own, never part of the metrics batch, so
 * an admin change is on disk before the request is answered.
 */

/*
 * Overlays the stored settings, targets and nodes on cfg; install-time fields are left alone. A
 * database that has never been configured leaves cfg as it was: defaults, no targets, no nodes.
 */
culse_err_t culse_storage_config_load(culse_storage_t *db, culse_config_t *cfg);
culse_err_t culse_storage_settings_save(culse_storage_t *db, const culse_config_t *cfg);
/* Replaces the whole target list, keeping the order of cfg->pings; the history of a target that is gone is removed. */
culse_err_t culse_storage_pings_save(culse_storage_t *db, const culse_config_t *cfg);
/*
 * Insert or update by id; an updated node keeps its place in the creation order. token_hash is the
 * BLAKE2b hash (CULSE_HASH_BYTES) of the node's bearer token, stored in the same row and the same
 * transaction; NULL leaves the stored hash as it is.
 */
culse_err_t culse_storage_node_save(culse_storage_t *db, const culse_node_cfg_t *node,
                                    const uint8_t *token_hash);
/* Calls fn for every node that has a token hash, in creation order. */
typedef void (*culse_node_token_fn)(const char *node_id, const uint8_t *token_hash, void *ud);
culse_err_t culse_storage_node_tokens_each(culse_storage_t *db, culse_node_token_fn fn, void *ud);
/* Removes the node, its token hash, its traffic ledger and all of its metric and TCPing history. */
culse_err_t culse_storage_node_delete(culse_storage_t *db, const char *node_id);

/*
 * Batch commit buffered metrics, ping samples, and traffic ledgers in ONE WAL transaction. Rows are
 * stored per minute and merged into what that minute already holds: metric means weighted by their
 * sample counts, ping probes counted (sent, answered, RTT sum/low/high), so no write replaces another.
 */
culse_err_t culse_storage_flush_batch(culse_storage_t *db,
                                      const culse_metric_row_t *metrics, size_t metric_cnt,
                                      const culse_ping_row_t *pings, size_t ping_cnt,
                                      const culse_traffic_ledger_t *ledgers, size_t ledger_cnt);

/*
 * One bounded step of the rollup (1m -> 10m and 1h, ping 1m -> 1h) and of the 7d / 30d / 366d
 * retention. Each step covers at most a few hours, resuming where the previous one stopped; that
 * point is kept in the database, so a restart does not start over. *out_more is set when a backlog
 * remains and the caller should step again soon (not necessarily at once).
 */
culse_err_t culse_storage_rollup_step(culse_storage_t *db, int64_t now_utc, bool *out_more);
/* Steps until nothing is left (tests and tools; the hub steps from its loop) */
culse_err_t culse_storage_rollup_and_prune(culse_storage_t *db, int64_t now_utc);
/* When the last complete rollup finished (unix seconds, kept across restarts); 0 if never */
int64_t culse_storage_last_rollup_utc(const culse_storage_t *db);

/* Load existing traffic ledger row for a node (returns false if none) */
bool culse_storage_load_ledger(culse_storage_t *db, const char *node_id, culse_traffic_ledger_t *out);

/* Update in-memory ledger safely across cycle resets, reboots, and interface changes */
void culse_ledger_apply_sample(culse_traffic_ledger_t *ledger,
                               int64_t now_utc, uint8_t reset_day,
                               const char *boot_id, uint64_t iface_hash,
                               uint64_t raw_rx, uint64_t raw_tx);

/* Admin correction: overwrite this cycle's counters; raw baselines are kept so counting continues */
void culse_ledger_set_usage(culse_traffic_ledger_t *ledger, const char *node_id,
                            int64_t now_utc, uint8_t reset_day,
                            uint64_t rx_bytes, uint64_t tx_bytes);

/* Admin correction: overwrite the lifetime counters; the cycle counters and baselines are untouched */
void culse_ledger_set_total(culse_traffic_ledger_t *ledger, const char *node_id,
                            uint64_t total_rx, uint64_t total_tx);

uint64_t culse_ledger_billed_bytes(const culse_traffic_ledger_t *ledger, culse_billing_mode_t mode);

/* Query time-series metrics for range ("1h","24h","7d","30d","1y") */
culse_err_t culse_storage_query_metrics(culse_storage_t *db, const char *node_id,
                                        const char *range, int64_t now_utc,
                                        culse_hist_point_t *out_pts, size_t cap, size_t *out_cnt);

/* Query TCPing history */
culse_err_t culse_storage_query_ping(culse_storage_t *db, const char *node_id,
                                     const char *range, int64_t now_utc,
                                     culse_ping_point_t *out_pts, size_t cap, size_t *out_cnt);

/* Load up to `limit` most-recent 1-minute ping_1m rows for (node_id, target_id), oldest -> newest */
typedef void (*culse_ping_hist_fn)(const char *node_id, uint16_t target_id,
                                   int64_t ts_min, uint32_t rtt_us, uint8_t ok, void *ud);
culse_err_t culse_storage_load_recent_pings(culse_storage_t *db, const char *node_id,
                                            uint16_t target_id, size_t limit,
                                            culse_ping_hist_fn fn, void *ud);

/* Consistent hot backup via SQLite VACUUM INTO */
culse_err_t culse_storage_backup(culse_storage_t *db, const char *dest_path);

/* Database file size in bytes (main + WAL) */
uint64_t culse_storage_disk_bytes(const culse_storage_t *db);

/*
 * When each node last reported (unix seconds), kept in its row so a restart knows which nodes were
 * seen before. culse_storage_node_save never touches it, and deleting the node removes it.
 */
typedef struct {
    char    node_id[32];
    int64_t last_seen;
} culse_node_seen_t;
/* Writes the times in one transaction; a node that no longer exists is skipped. */
culse_err_t culse_storage_last_seen_save(culse_storage_t *db, const culse_node_seen_t *rows, size_t n);
/* Calls fn for every node that has reported at least once, in creation order. */
typedef void (*culse_last_seen_fn)(const char *node_id, int64_t last_seen, void *ud);
culse_err_t culse_storage_last_seen_each(culse_storage_t *db, culse_last_seen_fn fn, void *ud);

/*
 * A backup (VACUUM INTO dest_path) made in a worker thread on a connection of its own, so the caller
 * is not held up. Poll until it is done; the copy at culse_storage_backup_path stays until the job is
 * released (open it first to keep reading it). Releasing an unfinished job stops it; nothing waits.
 * An in-memory database is copied at once, on the caller's connection.
 */
typedef struct culse_backup_job culse_backup_job_t;
culse_err_t culse_storage_backup_start(culse_storage_t *db, const char *dest_path, culse_backup_job_t **out_job);
/* True once finished, with its outcome in *out_result */
bool culse_storage_backup_poll(culse_backup_job_t *job, culse_err_t *out_result);
const char *culse_storage_backup_path(const culse_backup_job_t *job);
void culse_storage_backup_release(culse_backup_job_t *job);
/* Test seam: the worker waits this long before it starts copying (0 = no wait) */
void culse_storage_set_backup_delay_ms(uint32_t ms);

#endif /* CULSE_STORAGE_H */
