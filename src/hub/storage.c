#include "culse/storage.h"
#include "culse/version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if CULSE_HAVE_SQLITE3
#include <sqlite3.h>
#endif

struct culse_storage {
    char db_path[256];
#if CULSE_HAVE_SQLITE3
    sqlite3 *conn;
#endif
};

static int64_t compute_cycle_key(int64_t now_utc, uint8_t reset_day) {
    if (reset_day < 1U || reset_day > 28U) reset_day = 1U;
    time_t t = (time_t)now_utc;
    struct tm g;
    if (gmtime_r(&t, &g) == NULL) return 0;
    int year = g.tm_year + 1900;
    int mon  = g.tm_mon + 1;
    if (g.tm_mday < (int)reset_day) {
        if (--mon < 1) { mon = 12; year--; }
    }
    return (int64_t)year * 100LL + (int64_t)mon;
}

void culse_ledger_apply_sample(culse_traffic_ledger_t *ledger,
                               int64_t now_utc, uint8_t reset_day,
                               const char *boot_id, uint64_t iface_hash,
                               uint64_t raw_rx, uint64_t raw_tx) {
    if (ledger == NULL) return;
    int64_t ckey = compute_cycle_key(now_utc, reset_day);
    const char *bid = (boot_id != NULL) ? boot_id : "";

    if (ledger->cycle_key != ckey) {
        /* New billing cycle */
        ledger->cycle_key = ckey;
        ledger->rx_bytes = 0ULL;
        ledger->tx_bytes = 0ULL;
        ledger->alerted_pct = 0U;
        ledger->last_raw_rx = raw_rx;
        ledger->last_raw_tx = raw_tx;
        ledger->iface_hash = iface_hash;
        size_t n = strnlen(bid, sizeof(ledger->boot_id) - 1U);
        memcpy(ledger->boot_id, bid, n);
        ledger->boot_id[n] = '\0';
        return;
    }

    bool same_boot = (ledger->boot_id[0] != '\0' && strcmp(ledger->boot_id, bid) == 0);
    bool same_if   = (ledger->iface_hash == iface_hash);

    if (same_boot && same_if) {
        if (raw_rx >= ledger->last_raw_rx) {
            ledger->rx_bytes += (raw_rx - ledger->last_raw_rx);
        }
        if (raw_tx >= ledger->last_raw_tx) {
            ledger->tx_bytes += (raw_tx - ledger->last_raw_tx);
        }
    }

    ledger->last_raw_rx = raw_rx;
    ledger->last_raw_tx = raw_tx;
    ledger->iface_hash = iface_hash;
    size_t n = strnlen(bid, sizeof(ledger->boot_id) - 1U);
    memcpy(ledger->boot_id, bid, n);
    ledger->boot_id[n] = '\0';
}

uint64_t culse_ledger_billed_bytes(const culse_traffic_ledger_t *ledger, culse_billing_mode_t mode) {
    if (ledger == NULL) return 0ULL;
    switch (mode) {
        case CULSE_BILL_OUTBOUND: return ledger->tx_bytes;
        case CULSE_BILL_MAX:      return ledger->rx_bytes > ledger->tx_bytes ? ledger->rx_bytes : ledger->tx_bytes;
        case CULSE_BILL_BOTH:
        default:                  return ledger->rx_bytes + ledger->tx_bytes;
    }
}

#if CULSE_HAVE_SQLITE3

static const char *k_schema_sql =
    "PRAGMA journal_mode=WAL;"
    "PRAGMA synchronous=NORMAL;"
    "PRAGMA busy_timeout=5000;"
    "PRAGMA temp_store=MEMORY;"
    "CREATE TABLE IF NOT EXISTS metrics_1m ("
    "  node_id TEXT NOT NULL,"
    "  ts INTEGER NOT NULL,"
    "  cpu INTEGER NOT NULL,"
    "  mem_pct INTEGER NOT NULL,"
    "  zram_pct INTEGER NOT NULL,"
    "  swap_pct INTEGER NOT NULL,"
    "  rx_bps INTEGER NOT NULL,"
    "  tx_bps INTEGER NOT NULL,"
    "  load1 INTEGER NOT NULL,"
    "  tcp INTEGER NOT NULL,"
    "  udp INTEGER NOT NULL,"
    "  PRIMARY KEY(node_id, ts)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS metrics_10m ("
    "  node_id TEXT NOT NULL,"
    "  ts INTEGER NOT NULL,"
    "  cpu_avg INTEGER NOT NULL, cpu_min INTEGER NOT NULL, cpu_max INTEGER NOT NULL,"
    "  mem_avg INTEGER NOT NULL, mem_min INTEGER NOT NULL, mem_max INTEGER NOT NULL,"
    "  zram_avg INTEGER NOT NULL, swap_avg INTEGER NOT NULL,"
    "  rx_avg INTEGER NOT NULL, rx_max INTEGER NOT NULL,"
    "  tx_avg INTEGER NOT NULL, tx_max INTEGER NOT NULL,"
    "  samples INTEGER NOT NULL,"
    "  PRIMARY KEY(node_id, ts)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS metrics_1h ("
    "  node_id TEXT NOT NULL,"
    "  ts INTEGER NOT NULL,"
    "  cpu_avg INTEGER NOT NULL, cpu_min INTEGER NOT NULL, cpu_max INTEGER NOT NULL,"
    "  mem_avg INTEGER NOT NULL, mem_min INTEGER NOT NULL, mem_max INTEGER NOT NULL,"
    "  zram_avg INTEGER NOT NULL, swap_avg INTEGER NOT NULL,"
    "  rx_avg INTEGER NOT NULL, rx_max INTEGER NOT NULL,"
    "  tx_avg INTEGER NOT NULL, tx_max INTEGER NOT NULL,"
    "  samples INTEGER NOT NULL,"
    "  PRIMARY KEY(node_id, ts)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS ping_1m ("
    "  node_id TEXT NOT NULL,"
    "  target_id INTEGER NOT NULL,"
    "  ts INTEGER NOT NULL,"
    "  rtt_us INTEGER NOT NULL,"
    "  ok INTEGER NOT NULL,"
    "  PRIMARY KEY(node_id, target_id, ts)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS ping_1h ("
    "  node_id TEXT NOT NULL,"
    "  target_id INTEGER NOT NULL,"
    "  ts INTEGER NOT NULL,"
    "  rtt_avg INTEGER NOT NULL, rtt_min INTEGER NOT NULL, rtt_max INTEGER NOT NULL,"
    "  loss_permille INTEGER NOT NULL,"
    "  samples INTEGER NOT NULL,"
    "  PRIMARY KEY(node_id, target_id, ts)"
    ") WITHOUT ROWID;"
    "CREATE TABLE IF NOT EXISTS traffic_ledger ("
    "  node_id TEXT PRIMARY KEY,"
    "  cycle_key INTEGER NOT NULL,"
    "  rx_bytes INTEGER NOT NULL,"
    "  tx_bytes INTEGER NOT NULL,"
    "  last_raw_rx INTEGER NOT NULL,"
    "  last_raw_tx INTEGER NOT NULL,"
    "  boot_id TEXT NOT NULL,"
    "  iface_hash INTEGER NOT NULL,"
    "  alerted_pct INTEGER NOT NULL DEFAULT 0"
    ") WITHOUT ROWID;";

static uint8_t pct_u64(uint64_t used, uint64_t total) {
    if (total == 0ULL) return 0U;
    uint64_t p = (used * 100ULL + (total / 2ULL)) / total;
    return (uint8_t)(p > 100ULL ? 100ULL : p);
}

culse_err_t culse_storage_open(const char *db_path, culse_storage_t **out_db) {
    if (db_path == NULL || db_path[0] == '\0' || out_db == NULL) return CULSE_ERR_INVAL;
    *out_db = NULL;

    culse_storage_t *db = calloc(1U, sizeof(*db));
    if (db == NULL) return CULSE_ERR_NOMEM;
    size_t n = strnlen(db_path, sizeof(db->db_path) - 1U);
    memcpy(db->db_path, db_path, n);
    db->db_path[n] = '\0';

    if (sqlite3_open(db_path, &db->conn) != SQLITE_OK) {
        CULSE_LOGE("storage", "sqlite3_open(%s) failed: %s", db_path,
                   db->conn ? sqlite3_errmsg(db->conn) : "oom");
        culse_storage_close(db);
        return CULSE_ERR_IO;
    }

    char *errmsg = NULL;
    if (sqlite3_exec(db->conn, k_schema_sql, NULL, NULL, &errmsg) != SQLITE_OK) {
        CULSE_LOGE("storage", "schema init failed: %s", errmsg ? errmsg : "unknown");
        sqlite3_free(errmsg);
        culse_storage_close(db);
        return CULSE_ERR_IO;
    }

    *out_db = db;
    return CULSE_OK;
}

void culse_storage_close(culse_storage_t *db) {
    if (db == NULL) return;
    if (db->conn != NULL) {
        (void)sqlite3_close(db->conn);
        db->conn = NULL;
    }
    free(db);
}

culse_err_t culse_storage_flush_batch(culse_storage_t *db,
                                      const culse_metric_row_t *metrics, size_t metric_cnt,
                                      const culse_ping_row_t *pings, size_t ping_cnt,
                                      const culse_traffic_ledger_t *ledgers, size_t ledger_cnt) {
    if (db == NULL || db->conn == NULL) return CULSE_ERR_INVAL;
    if (metric_cnt == 0U && ping_cnt == 0U && ledger_cnt == 0U) return CULSE_OK;

    if (sqlite3_exec(db->conn, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK) {
        return CULSE_ERR_IO;
    }

    culse_err_t res = CULSE_OK;
    sqlite3_stmt *st = NULL;

    if (metric_cnt > 0U && metrics != NULL) {
        const char *sql =
            "INSERT OR REPLACE INTO metrics_1m "
            "(node_id,ts,cpu,mem_pct,zram_pct,swap_pct,rx_bps,tx_bps,load1,tcp,udp) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) {
            res = CULSE_ERR_IO;
            goto done;
        }
        for (size_t i = 0; i < metric_cnt; i++) {
            const culse_metric_row_t *r = &metrics[i];
            int64_t ts_min = (r->ts / 60LL) * 60LL;
            sqlite3_reset(st);
            sqlite3_bind_text(st, 1, r->node_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, ts_min);
            sqlite3_bind_int(st, 3, (int)r->m.cpu_permille);
            sqlite3_bind_int(st, 4, (int)pct_u64(r->m.mem_used_bytes, r->m.mem_total_bytes));
            sqlite3_bind_int(st, 5, (int)pct_u64(r->m.zram_orig_bytes, r->m.zram_total_bytes));
            sqlite3_bind_int(st, 6, (int)pct_u64(r->m.swap_used_bytes, r->m.swap_total_bytes));
            sqlite3_bind_int64(st, 7, (sqlite3_int64)r->m.net_rx_bps);
            sqlite3_bind_int64(st, 8, (sqlite3_int64)r->m.net_tx_bps);
            sqlite3_bind_int(st, 9, (int)r->m.load1_x100);
            sqlite3_bind_int(st, 10, (int)r->m.tcp_conns);
            sqlite3_bind_int(st, 11, (int)r->m.udp_conns);
            if (sqlite3_step(st) != SQLITE_DONE) { res = CULSE_ERR_IO; break; }
        }
        sqlite3_finalize(st);
        st = NULL;
        if (res != CULSE_OK) goto done;
    }

    if (ping_cnt > 0U && pings != NULL) {
        const char *sql =
            "INSERT OR REPLACE INTO ping_1m (node_id,target_id,ts,rtt_us,ok) "
            "VALUES (?,?,?,?,?);";
        if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) {
            res = CULSE_ERR_IO;
            goto done;
        }
        for (size_t i = 0; i < ping_cnt; i++) {
            const culse_ping_row_t *p = &pings[i];
            int64_t ts_min = (p->ts / 60LL) * 60LL;
            sqlite3_reset(st);
            sqlite3_bind_text(st, 1, p->node_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, (int)p->target_id);
            sqlite3_bind_int64(st, 3, ts_min);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)p->rtt_us);
            sqlite3_bind_int(st, 5, (int)p->ok);
            if (sqlite3_step(st) != SQLITE_DONE) { res = CULSE_ERR_IO; break; }
        }
        sqlite3_finalize(st);
        st = NULL;
        if (res != CULSE_OK) goto done;
    }

    if (ledger_cnt > 0U && ledgers != NULL) {
        const char *sql =
            "INSERT OR REPLACE INTO traffic_ledger "
            "(node_id,cycle_key,rx_bytes,tx_bytes,last_raw_rx,last_raw_tx,boot_id,iface_hash,alerted_pct) "
            "VALUES (?,?,?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) {
            res = CULSE_ERR_IO;
            goto done;
        }
        for (size_t i = 0; i < ledger_cnt; i++) {
            const culse_traffic_ledger_t *l = &ledgers[i];
            sqlite3_reset(st);
            sqlite3_bind_text(st, 1, l->node_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, l->cycle_key);
            sqlite3_bind_int64(st, 3, (sqlite3_int64)l->rx_bytes);
            sqlite3_bind_int64(st, 4, (sqlite3_int64)l->tx_bytes);
            sqlite3_bind_int64(st, 5, (sqlite3_int64)l->last_raw_rx);
            sqlite3_bind_int64(st, 6, (sqlite3_int64)l->last_raw_tx);
            sqlite3_bind_text(st, 7, l->boot_id, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 8, (sqlite3_int64)l->iface_hash);
            sqlite3_bind_int(st, 9, (int)l->alerted_pct);
            if (sqlite3_step(st) != SQLITE_DONE) { res = CULSE_ERR_IO; break; }
        }
        sqlite3_finalize(st);
        st = NULL;
    }

done:
    if (res == CULSE_OK) {
        if (sqlite3_exec(db->conn, "COMMIT;", NULL, NULL, NULL) != SQLITE_OK) {
            res = CULSE_ERR_IO;
            (void)sqlite3_exec(db->conn, "ROLLBACK;", NULL, NULL, NULL);
        }
    } else {
        (void)sqlite3_exec(db->conn, "ROLLBACK;", NULL, NULL, NULL);
    }
    return res;
}

culse_err_t culse_storage_rollup_and_prune(culse_storage_t *db, int64_t now_utc) {
    if (db == NULL || db->conn == NULL) return CULSE_ERR_INVAL;

    static const char *const rollup_sql =
        "BEGIN IMMEDIATE;"
        "INSERT OR REPLACE INTO metrics_10m "
        "  (node_id,ts,cpu_avg,cpu_min,cpu_max,mem_avg,mem_min,mem_max,zram_avg,swap_avg,rx_avg,rx_max,tx_avg,tx_max,samples) "
        "SELECT node_id,(ts/600)*600,"
        "  CAST(AVG(cpu) AS INTEGER),MIN(cpu),MAX(cpu),"
        "  CAST(AVG(mem_pct) AS INTEGER),MIN(mem_pct),MAX(mem_pct),"
        "  CAST(AVG(zram_pct) AS INTEGER),CAST(AVG(swap_pct) AS INTEGER),"
        "  CAST(AVG(rx_bps) AS INTEGER),MAX(rx_bps),"
        "  CAST(AVG(tx_bps) AS INTEGER),MAX(tx_bps),COUNT(*) "
        "FROM metrics_1m GROUP BY node_id,(ts/600)*600;"
        "INSERT OR REPLACE INTO metrics_1h "
        "  (node_id,ts,cpu_avg,cpu_min,cpu_max,mem_avg,mem_min,mem_max,zram_avg,swap_avg,rx_avg,rx_max,tx_avg,tx_max,samples) "
        "SELECT node_id,(ts/3600)*3600,"
        "  CAST(AVG(cpu_avg) AS INTEGER),MIN(cpu_min),MAX(cpu_max),"
        "  CAST(AVG(mem_avg) AS INTEGER),MIN(mem_min),MAX(mem_max),"
        "  CAST(AVG(zram_avg) AS INTEGER),CAST(AVG(swap_avg) AS INTEGER),"
        "  CAST(AVG(rx_avg) AS INTEGER),MAX(rx_max),"
        "  CAST(AVG(tx_avg) AS INTEGER),MAX(tx_max),SUM(samples) "
        "FROM metrics_10m GROUP BY node_id,(ts/3600)*3600;"
        "INSERT OR REPLACE INTO ping_1h "
        "  (node_id,target_id,ts,rtt_avg,rtt_min,rtt_max,loss_permille,samples) "
        "SELECT node_id,target_id,(ts/3600)*3600,"
        "  COALESCE(CAST(AVG(CASE WHEN ok=1 THEN rtt_us END) AS INTEGER),0),"
        "  COALESCE(MIN(CASE WHEN ok=1 THEN rtt_us END),0),"
        "  COALESCE(MAX(CASE WHEN ok=1 THEN rtt_us END),0),"
        "  CAST((SUM(CASE WHEN ok=0 THEN 1 ELSE 0 END)*1000)/COUNT(*) AS INTEGER),COUNT(*) "
        "FROM ping_1m GROUP BY node_id,target_id,(ts/3600)*3600;"
        "COMMIT;";

    if (sqlite3_exec(db->conn, rollup_sql, NULL, NULL, NULL) != SQLITE_OK) {
        (void)sqlite3_exec(db->conn, "ROLLBACK;", NULL, NULL, NULL);
        return CULSE_ERR_IO;
    }

    /* Enforce 7d / 30d / 366d retention */
    const struct { const char *sql; int64_t cutoff; } prunes[] = {
        { "DELETE FROM metrics_1m WHERE ts < ?;",  now_utc - 7LL   * 86400LL },
        { "DELETE FROM metrics_10m WHERE ts < ?;", now_utc - 30LL  * 86400LL },
        { "DELETE FROM metrics_1h WHERE ts < ?;",  now_utc - 366LL * 86400LL },
        { "DELETE FROM ping_1m WHERE ts < ?;",     now_utc - 7LL   * 86400LL },
        { "DELETE FROM ping_1h WHERE ts < ?;",     now_utc - 366LL * 86400LL }
    };

    (void)sqlite3_exec(db->conn, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    for (size_t i = 0; i < sizeof(prunes) / sizeof(prunes[0]); i++) {
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db->conn, prunes[i].sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, prunes[i].cutoff);
            (void)sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }
    (void)sqlite3_exec(db->conn, "COMMIT;", NULL, NULL, NULL);
    return CULSE_OK;
}

bool culse_storage_load_ledger(culse_storage_t *db, const char *node_id, culse_traffic_ledger_t *out) {
    if (db == NULL || db->conn == NULL || node_id == NULL || out == NULL) return false;
    memset(out, 0, sizeof(*out));
    size_t n = strnlen(node_id, sizeof(out->node_id) - 1U);
    memcpy(out->node_id, node_id, n);

    const char *sql =
        "SELECT cycle_key,rx_bytes,tx_bytes,last_raw_rx,last_raw_tx,boot_id,iface_hash,alerted_pct "
        "FROM traffic_ledger WHERE node_id = ?;";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return false;
    sqlite3_bind_text(st, 1, node_id, -1, SQLITE_TRANSIENT);

    bool found = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        found = true;
        out->cycle_key   = sqlite3_column_int64(st, 0);
        out->rx_bytes    = (uint64_t)sqlite3_column_int64(st, 1);
        out->tx_bytes    = (uint64_t)sqlite3_column_int64(st, 2);
        out->last_raw_rx = (uint64_t)sqlite3_column_int64(st, 3);
        out->last_raw_tx = (uint64_t)sqlite3_column_int64(st, 4);
        const unsigned char *bid = sqlite3_column_text(st, 5);
        if (bid != NULL) {
            size_t bl = strnlen((const char *)bid, sizeof(out->boot_id) - 1U);
            memcpy(out->boot_id, bid, bl);
            out->boot_id[bl] = '\0';
        }
        out->iface_hash  = (uint64_t)sqlite3_column_int64(st, 6);
        out->alerted_pct = (uint8_t)sqlite3_column_int(st, 7);
    }
    sqlite3_finalize(st);
    return found;
}

static int64_t range_span_sec(const char *range) {
    if (strcmp(range, "1h") == 0)  return 3600LL;
    if (strcmp(range, "24h") == 0) return 86400LL;
    if (strcmp(range, "7d") == 0)  return 7LL * 86400LL;
    if (strcmp(range, "30d") == 0) return 30LL * 86400LL;
    if (strcmp(range, "1y") == 0)  return 366LL * 86400LL;
    return 86400LL;
}

culse_err_t culse_storage_query_metrics(culse_storage_t *db, const char *node_id,
                                        const char *range, int64_t now_utc,
                                        bool fine_grained,
                                        culse_hist_point_t *out_pts, size_t cap, size_t *out_cnt) {
    if (db == NULL || db->conn == NULL || node_id == NULL || range == NULL ||
        out_pts == NULL || out_cnt == NULL) {
        return CULSE_ERR_INVAL;
    }
    *out_cnt = 0U;

    int64_t span = range_span_sec(range);
    int64_t since = now_utc - span;
    size_t max_pts = fine_grained ? 360U : 120U;
    if (max_pts > cap) max_pts = cap;
    if (max_pts == 0U) return CULSE_OK;

    int64_t bucket = span / (int64_t)max_pts;
    if (bucket < 60LL) bucket = 60LL;

    const char *sql = NULL;
    if (strcmp(range, "1h") == 0 || (strcmp(range, "24h") == 0 && fine_grained)) {
        sql = "SELECT (ts/?)*? AS b,"
              " CAST(AVG(cpu) AS INTEGER), MIN(cpu), MAX(cpu),"
              " CAST(AVG(mem_pct) AS INTEGER), MIN(mem_pct), MAX(mem_pct),"
              " CAST(AVG(zram_pct) AS INTEGER), CAST(AVG(swap_pct) AS INTEGER),"
              " CAST(AVG(rx_bps) AS INTEGER), MAX(rx_bps),"
              " CAST(AVG(tx_bps) AS INTEGER), MAX(tx_bps) "
              "FROM metrics_1m WHERE node_id=? AND ts>=? GROUP BY b ORDER BY b ASC LIMIT ?;";
    } else if (strcmp(range, "1y") == 0) {
        sql = "SELECT (ts/?)*? AS b,"
              " CAST(AVG(cpu_avg) AS INTEGER), MIN(cpu_min), MAX(cpu_max),"
              " CAST(AVG(mem_avg) AS INTEGER), MIN(mem_min), MAX(mem_max),"
              " CAST(AVG(zram_avg) AS INTEGER), CAST(AVG(swap_avg) AS INTEGER),"
              " CAST(AVG(rx_avg) AS INTEGER), MAX(rx_max),"
              " CAST(AVG(tx_avg) AS INTEGER), MAX(tx_max) "
              "FROM metrics_1h WHERE node_id=? AND ts>=? GROUP BY b ORDER BY b ASC LIMIT ?;";
    } else {
        sql = "SELECT (ts/?)*? AS b,"
              " CAST(AVG(cpu_avg) AS INTEGER), MIN(cpu_min), MAX(cpu_max),"
              " CAST(AVG(mem_avg) AS INTEGER), MIN(mem_min), MAX(mem_max),"
              " CAST(AVG(zram_avg) AS INTEGER), CAST(AVG(swap_avg) AS INTEGER),"
              " CAST(AVG(rx_avg) AS INTEGER), MAX(rx_max),"
              " CAST(AVG(tx_avg) AS INTEGER), MAX(tx_max) "
              "FROM metrics_10m WHERE node_id=? AND ts>=? GROUP BY b ORDER BY b ASC LIMIT ?;";
    }

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return CULSE_ERR_IO;
    sqlite3_bind_int64(st, 1, bucket);
    sqlite3_bind_int64(st, 2, bucket);
    sqlite3_bind_text(st, 3, node_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, since);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)max_pts);

    size_t cnt = 0;
    while (sqlite3_step(st) == SQLITE_ROW && cnt < max_pts) {
        culse_hist_point_t *pt = &out_pts[cnt++];
        pt->ts       = sqlite3_column_int64(st, 0);
        pt->cpu_avg  = (uint16_t)sqlite3_column_int(st, 1);
        pt->cpu_min  = (uint16_t)sqlite3_column_int(st, 2);
        pt->cpu_max  = (uint16_t)sqlite3_column_int(st, 3);
        pt->mem_avg  = (uint8_t)sqlite3_column_int(st, 4);
        pt->mem_min  = (uint8_t)sqlite3_column_int(st, 5);
        pt->mem_max  = (uint8_t)sqlite3_column_int(st, 6);
        pt->zram_avg = (uint8_t)sqlite3_column_int(st, 7);
        pt->swap_avg = (uint8_t)sqlite3_column_int(st, 8);
        pt->rx_avg   = (uint64_t)sqlite3_column_int64(st, 9);
        pt->rx_max   = (uint64_t)sqlite3_column_int64(st, 10);
        pt->tx_avg   = (uint64_t)sqlite3_column_int64(st, 11);
        pt->tx_max   = (uint64_t)sqlite3_column_int64(st, 12);
    }
    sqlite3_finalize(st);
    *out_cnt = cnt;
    return CULSE_OK;
}

culse_err_t culse_storage_query_ping(culse_storage_t *db, const char *node_id,
                                     const char *range, int64_t now_utc,
                                     culse_ping_point_t *out_pts, size_t cap, size_t *out_cnt) {
    if (db == NULL || db->conn == NULL || node_id == NULL || range == NULL ||
        out_pts == NULL || out_cnt == NULL) {
        return CULSE_ERR_INVAL;
    }
    *out_cnt = 0U;

    int64_t span = range_span_sec(range);
    int64_t since = now_utc - span;
    int64_t bucket = span / 120LL;
    if (bucket < 60LL) bucket = 60LL;

    const char *sql = (strcmp(range, "1h") == 0 || strcmp(range, "24h") == 0)
        ? "SELECT (ts/?)*? AS b, target_id,"
          " COALESCE(CAST(AVG(CASE WHEN ok=1 THEN rtt_us END) AS INTEGER),0),"
          " COALESCE(MIN(CASE WHEN ok=1 THEN rtt_us END),0),"
          " COALESCE(MAX(CASE WHEN ok=1 THEN rtt_us END),0),"
          " CAST((SUM(CASE WHEN ok=0 THEN 1 ELSE 0 END)*1000)/COUNT(*) AS INTEGER) "
          "FROM ping_1m WHERE node_id=? AND ts>=? GROUP BY target_id, b ORDER BY b ASC LIMIT ?;"
        : "SELECT (ts/?)*? AS b, target_id,"
          " CAST(AVG(rtt_avg) AS INTEGER), MIN(rtt_min), MAX(rtt_max),"
          " CAST(AVG(loss_permille) AS INTEGER) "
          "FROM ping_1h WHERE node_id=? AND ts>=? GROUP BY target_id, b ORDER BY b ASC LIMIT ?;";

    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return CULSE_ERR_IO;
    sqlite3_bind_int64(st, 1, bucket);
    sqlite3_bind_int64(st, 2, bucket);
    sqlite3_bind_text(st, 3, node_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, since);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)cap);

    size_t cnt = 0;
    while (sqlite3_step(st) == SQLITE_ROW && cnt < cap) {
        culse_ping_point_t *pt = &out_pts[cnt++];
        pt->ts            = sqlite3_column_int64(st, 0);
        pt->target_id     = (uint16_t)sqlite3_column_int(st, 1);
        pt->rtt_avg_us    = (uint32_t)sqlite3_column_int64(st, 2);
        pt->rtt_min_us    = (uint32_t)sqlite3_column_int64(st, 3);
        pt->rtt_max_us    = (uint32_t)sqlite3_column_int64(st, 4);
        pt->loss_permille = (uint16_t)sqlite3_column_int(st, 5);
    }
    sqlite3_finalize(st);
    *out_cnt = cnt;
    return CULSE_OK;
}

culse_err_t culse_storage_backup(culse_storage_t *db, const char *dest_path) {
    if (db == NULL || db->conn == NULL || dest_path == NULL || dest_path[0] == '\0') {
        return CULSE_ERR_INVAL;
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db->conn, "VACUUM INTO ?;", -1, &st, NULL) != SQLITE_OK) {
        return CULSE_ERR_IO;
    }
    sqlite3_bind_text(st, 1, dest_path, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    return (rc == SQLITE_DONE) ? CULSE_OK : CULSE_ERR_IO;
}

uint64_t culse_storage_disk_bytes(const culse_storage_t *db) {
    if (db == NULL || db->db_path[0] == '\0') return 0ULL;
    uint64_t total = 0;
    struct stat st;
    if (stat(db->db_path, &st) == 0) total += (uint64_t)st.st_size;
    char wal[280];
    (void)snprintf(wal, sizeof(wal), "%s-wal", db->db_path);
    if (stat(wal, &st) == 0) total += (uint64_t)st.st_size;
    return total;
}

#else /* !CULSE_HAVE_SQLITE3 */

culse_err_t culse_storage_open(const char *db_path, culse_storage_t **out_db) {
    (void)db_path; (void)out_db; return CULSE_ERR_UNSUPPORTED;
}
void culse_storage_close(culse_storage_t *db) { free(db); }
culse_err_t culse_storage_flush_batch(culse_storage_t *db,
                                      const culse_metric_row_t *m, size_t mc,
                                      const culse_ping_row_t *p, size_t pc,
                                      const culse_traffic_ledger_t *l, size_t lc) {
    (void)db; (void)m; (void)mc; (void)p; (void)pc; (void)l; (void)lc;
    return CULSE_ERR_UNSUPPORTED;
}
culse_err_t culse_storage_rollup_and_prune(culse_storage_t *db, int64_t now) {
    (void)db; (void)now; return CULSE_ERR_UNSUPPORTED;
}
bool culse_storage_load_ledger(culse_storage_t *db, const char *nid, culse_traffic_ledger_t *out) {
    (void)db; (void)nid; (void)out; return false;
}
culse_err_t culse_storage_query_metrics(culse_storage_t *db, const char *nid, const char *r,
                                        int64_t now, bool f, culse_hist_point_t *o, size_t c, size_t *oc) {
    (void)db; (void)nid; (void)r; (void)now; (void)f; (void)o; (void)c; (void)oc;
    return CULSE_ERR_UNSUPPORTED;
}
culse_err_t culse_storage_query_ping(culse_storage_t *db, const char *nid, const char *r,
                                     int64_t now, culse_ping_point_t *o, size_t c, size_t *oc) {
    (void)db; (void)nid; (void)r; (void)now; (void)o; (void)c; (void)oc;
    return CULSE_ERR_UNSUPPORTED;
}
culse_err_t culse_storage_backup(culse_storage_t *db, const char *dest) {
    (void)db; (void)dest; return CULSE_ERR_UNSUPPORTED;
}
uint64_t culse_storage_disk_bytes(const culse_storage_t *db) { (void)db; return 0ULL; }

#endif
