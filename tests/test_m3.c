#include "culse/agent_client.h"
#include "culse/auth.h"
#include "culse/config.h"
#include "culse/geoip.h"
#include "culse/http.h"
#include "culse/hub.h"
#include "culse/net.h"
#include "culse/storage.h"
#include "culse/version.h"
#include "culse/ws.h"

#include "yyjson.h"

#if CULSE_HAVE_SQLITE3
#include <sqlite3.h>
#endif

#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000L, .tv_nsec = (ms % 1000L) * 1000000L };
    (void)nanosleep(&ts, NULL);
}

static void unlink_db(const char *db_path) {
    char side[320];
    (void)unlink(db_path);
    (void)snprintf(side, sizeof(side), "%s-wal", db_path);
    (void)unlink(side);
    (void)snprintf(side, sizeof(side), "%s-shm", db_path);
    (void)unlink(side);
}

/* culse.ini as the installer writes it, plus whatever a test wants to append. */
static void write_ini(const char *ini_path, const char *db_path, const char *sec_path, const char *extra) {
    FILE *fp = fopen(ini_path, "w");
    assert(fp != NULL);
    fprintf(fp, "[hub]\nlisten_addr = 127.0.0.1\nlisten_port = 28080\nsqlite_path = %s\nsecrets_file = %s\n%s",
            db_path, sec_path, extra ? extra : "");
    assert(fclose(fp) == 0);
}

static size_t slurp(const char *path, char *out, size_t cap) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    size_t n = fread(out, 1U, cap - 1U, fp);
    out[n] = '\0';
    assert(fclose(fp) == 0);
    return n;
}

/* What a restart would load: a second connection reading the configuration tables. */
static void load_db_config(const char *db_path, culse_config_t *out) {
    culse_storage_t *db = NULL;
    culse_config_init_defaults(out);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_config_load(db, out) == CULSE_OK);
    culse_storage_close(db);
}

/* What the back office would have stored: settings, targets and nodes, each through its own call. */
static void seed_db_config(const char *db_path, const culse_config_t *cfg) {
    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_settings_save(db, cfg) == CULSE_OK);
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);
    for (size_t i = 0; i < cfg->node_count; i++) {
        assert(culse_storage_node_save(db, &cfg->nodes[i], NULL) == CULSE_OK);
    }
    culse_storage_close(db);
}

/* The one-time token in the answer to a node's creation. */
static void take_token(const char *resp, char *out, size_t cap) {
    const char *p = strstr(resp, "\"token\":\"");
    assert(p != NULL);
    p += 9;
    const char *end = strchr(p, '"');
    assert(end != NULL && (size_t)(end - p) < cap);
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = '\0';
    assert(strncmp(out, "culse_tk_", 9U) == 0);
}

static const culse_node_cfg_t *cfg_node(const culse_config_t *cfg, const char *id) {
    for (size_t i = 0; i < cfg->node_count; i++) {
        if (strcmp(cfg->nodes[i].id, id) == 0) return &cfg->nodes[i];
    }
    return NULL;
}

static void test_geoip_resolution(void) {
    /* No database file is the normal state of a new hub: nothing loaded, nothing resolved */
    culse_geoip_t *g = culse_geoip_open(NULL);
    assert(g != NULL);
    assert(!culse_geoip_is_mmdb_active(g));

    culse_geo_result_t r;
    assert(!culse_geoip_lookup_ip(g, "185.218.144.27", &r));
    assert(r.region[0] == '\0' && !r.has_coords);
    assert(!culse_geoip_lookup_ip(g, "", &r) && !culse_geoip_lookup_ip(g, NULL, &r));
    assert(!culse_geoip_lookup_ip(NULL, "185.218.144.27", &r));
    culse_geoip_close(g);

    g = culse_geoip_open("/tmp/culse_no_such_file.mmdb");
    assert(g != NULL && !culse_geoip_is_mmdb_active(g));
    culse_geoip_close(g);

    /* A stored code gets its label and centroid from the built-in table */
    culse_geoip_describe("at", &r);
    assert(strcmp(r.region, "AT") == 0 && r.name[0] != '\0');
    assert(r.has_coords && r.lat > 45.0 && r.lon > 10.0);
    culse_geoip_describe("ZZ", &r);
    assert(strcmp(r.region, "ZZ") == 0 && strcmp(r.name, "ZZ") == 0 && !r.has_coords);
    culse_geoip_describe("", &r);
    assert(r.region[0] == '\0' && r.name[0] == '\0' && !r.has_coords);
    culse_geoip_describe(NULL, &r);
    assert(r.region[0] == '\0' && !r.has_coords);
}

static void test_auth_and_ratelimit(void) {
    char sec_path[128];
    (void)snprintf(sec_path, sizeof(sec_path), "/tmp/culse_sec_%ld.ini", (long)getpid());
    (void)unlink(sec_path);

    culse_auth_t auth;
    culse_auth_init(&auth, sec_path);
    auth.argon2_mem_kib = 1024U; /* fast for unit test */
    auth.argon2_passes = 2U;

    assert(culse_auth_load_or_bootstrap(&auth, "admin-pass-123", NULL, 0U) == CULSE_OK);
    assert(strcmp(auth.admin_password, "admin-pass-123") == 0);

    /* Verify file permission is 0600 */
    struct stat st;
    assert(stat(sec_path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    /* The username defaults to "admin"; login needs both halves right */
    assert(strcmp(auth.admin_user, "admin") == 0);
    char sid[CULSE_SID_HEX_LEN + 1U];
    assert(culse_auth_login(&auth, "10.0.0.1", "admin", "admin-pass-123", sid) == CULSE_OK);
    assert(culse_auth_verify_session(&auth, sid) == true);
    culse_auth_logout(&auth, sid);
    assert(culse_auth_verify_session(&auth, sid) == false);

    /* A wrong username fails exactly like a wrong password, right password or not */
    assert(culse_auth_login(&auth, "10.0.0.2", "root", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(sid[0] == '\0');
    assert(culse_auth_login(&auth, "10.0.0.2", "Admin", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.2", "admi", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.2", "admin2", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.2", "admin", "admin-pass-123", sid) == CULSE_OK);
    assert(culse_auth_login(&auth, "10.0.0.3", "", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.3", "admin-admin-admin-admin-admin-admin-admin",
                            "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.3", "admin", "", sid) == CULSE_ERR_AUTH);

    /* Brute-force rate limit: wrong usernames and wrong passwords fill the same bucket */
    for (int i = 0; i < 5; i++) {
        const char *u = (i % 2 == 0) ? "admin" : "nobody";
        const char *p = (i % 2 == 0) ? "wrong" : "admin-pass-123";
        assert(culse_auth_login(&auth, "10.0.0.99", u, p, sid) == CULSE_ERR_AUTH);
    }
    assert(culse_auth_login(&auth, "10.0.0.99", "admin", "admin-pass-123", sid) == CULSE_ERR_LIMIT);

    /* Username rules: 1-32 of [A-Za-z0-9_.-] */
    assert(culse_auth_username_valid("a") && culse_auth_username_valid("Ops.Team_01-x"));
    assert(culse_auth_username_valid("abcdefghijklmnopqrstuvwxyz012345"));   /* 32 */
    assert(!culse_auth_username_valid("abcdefghijklmnopqrstuvwxyz0123456")); /* 33 */
    assert(!culse_auth_username_valid("") && !culse_auth_username_valid(NULL));
    assert(!culse_auth_username_valid("has space") && !culse_auth_username_valid("a/b"));
    assert(!culse_auth_username_valid("x=y") && !culse_auth_username_valid("caf\xc3\xa9"));
    assert(culse_auth_set_username(&auth, "has space") == CULSE_ERR_INVAL);
    assert(strcmp(auth.admin_user, "admin") == 0);

    /* Renaming keeps the password, retires the old name, and is written to the 0600 file */
    assert(culse_auth_set_username(&auth, "abcdefghijklmnopqrstuvwxyz012345") == CULSE_OK);
    assert(culse_auth_login(&auth, "10.0.0.4", "abcdefghijklmnopqrstuvwxyz012345", "admin-pass-123", sid) == CULSE_OK);
    assert(culse_auth_login(&auth, "10.0.0.4", "abcdefghijklmnopqrstuvwxyz01234", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_set_username(&auth, "ops.team-1") == CULSE_OK);
    assert(culse_auth_login(&auth, "10.0.0.4", "admin", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.4", "ops.team-1", "admin-pass-123", sid) == CULSE_OK);
    assert(stat(sec_path, &st) == 0 && (st.st_mode & 0777) == 0600);

    culse_auth_t reloaded;
    culse_auth_init(&reloaded, sec_path);
    assert(culse_auth_load_or_bootstrap(&reloaded, NULL, NULL, 0U) == CULSE_OK);
    assert(strcmp(reloaded.admin_user, "ops.team-1") == 0);
    assert(culse_auth_login(&reloaded, "10.0.0.5", "ops.team-1", "admin-pass-123", sid) == CULSE_OK);

    /* A secrets file from before usernames existed keeps working as "admin" */
    char legacy_path[160];
    (void)snprintf(legacy_path, sizeof(legacy_path), "%s.legacy", sec_path);
    FILE *lf = fopen(legacy_path, "w");
    assert(lf != NULL);
    fprintf(lf, "admin_password_hash = %s\n", auth.admin_pw_hash);
    assert(fclose(lf) == 0);
    culse_auth_t legacy;
    culse_auth_init(&legacy, legacy_path);
    assert(culse_auth_load_or_bootstrap(&legacy, NULL, NULL, 0U) == CULSE_OK);
    assert(strcmp(legacy.admin_user, "admin") == 0);
    assert(culse_auth_login(&legacy, "10.0.0.6", "admin", "admin-pass-123", sid) == CULSE_OK);
    assert(legacy.admin_password[0] == '\0');
    {
        FILE *chk = fopen(legacy_path, "r");
        char kept[512];
        assert(chk != NULL && fgets(kept, sizeof(kept), chk) != NULL);
        assert(strstr(kept, "admin_password =") == NULL);
        assert(fclose(chk) == 0);
    }
    (void)unlink(legacy_path);

    assert(culse_auth_set_password(&auth, "admin-pass-456") == CULSE_OK);
    assert(strcmp(auth.admin_password, "admin-pass-456") == 0);
    assert(culse_auth_login(&auth, "10.0.0.7", "ops.team-1", "admin-pass-123", sid) == CULSE_ERR_AUTH);
    assert(culse_auth_login(&auth, "10.0.0.7", "ops.team-1", "admin-pass-456", sid) == CULSE_OK);
    culse_auth_t changed;
    culse_auth_init(&changed, sec_path);
    assert(culse_auth_load_or_bootstrap(&changed, NULL, NULL, 0U) == CULSE_OK);
    assert(strcmp(changed.admin_password, "admin-pass-456") == 0);

    /* Node bearer token issue + constant-time verify + revoke */
    char tok[128], nid[32];
    assert(culse_auth_issue_node_token(&auth, "at-vie", tok, sizeof(tok)) == CULSE_OK);
    assert(strncmp(tok, "culse_tk_", 9U) == 0);
    assert(culse_auth_verify_node_token(&auth, tok, nid, sizeof(nid)) == true);
    assert(strcmp(nid, "at-vie") == 0);

    assert(culse_auth_revoke_node_token(&auth, "at-vie") == CULSE_OK);
    assert(culse_auth_verify_node_token(&auth, tok, nid, sizeof(nid)) == false);

    (void)unlink(sec_path);
}

static void test_storage_rollup_ledger_backup(void) {
    char db_path[128], bak_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_db_%ld.db", (long)getpid());
    (void)snprintf(bak_path, sizeof(bak_path), "/tmp/culse_bak_%ld.db", (long)getpid());
    (void)unlink(db_path);
    (void)unlink(bak_path);

    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);

    int64_t now = 1796470000LL;
    culse_metric_row_t rows[3];
    memset(rows, 0, sizeof(rows));

    /* Recent point (10m ago) */
    strcpy(rows[0].node_id, "at-vie");
    rows[0].ts = now - 600LL;
    rows[0].cpu_permille = 250U;
    rows[0].mem_pct = 50U;
    rows[0].rx_bps = 100000ULL;

    /* Older point (10 days ago -> should prune from 1m, remain in 10m & 1h) */
    strcpy(rows[1].node_id, "at-vie");
    rows[1].ts = now - 10LL * 86400LL;
    rows[1].cpu_permille = 500U;
    rows[1].mem_pct = 75U;

    /* Expired point (400 days ago -> pruned from all tiers) */
    strcpy(rows[2].node_id, "at-vie");
    rows[2].ts = now - 400LL * 86400LL;
    rows[2].cpu_permille = 900U;

    /* Traffic ledger across reboot + 3 billing modes */
    culse_traffic_ledger_t led;
    memset(&led, 0, sizeof(led));
    strcpy(led.node_id, "at-vie");
    culse_ledger_apply_sample(&led, now, 1U, "boot-1", 0x1111ULL, 1000ULL, 500ULL);
    culse_ledger_apply_sample(&led, now + 10, 1U, "boot-1", 0x1111ULL, 1600ULL, 900ULL);
    /* Reboot resets raw counters without losing prior 600 rx / 400 tx */
    culse_ledger_apply_sample(&led, now + 20, 1U, "boot-2", 0x1111ULL, 50ULL, 20ULL);
    culse_ledger_apply_sample(&led, now + 30, 1U, "boot-2", 0x1111ULL, 150ULL, 120ULL);
    assert(led.rx_bytes == 700ULL && led.tx_bytes == 500ULL);
    assert(culse_ledger_billed_bytes(&led, CULSE_BILL_BOTH) == 1200ULL);
    assert(culse_ledger_billed_bytes(&led, CULSE_BILL_OUTBOUND) == 500ULL);
    assert(culse_ledger_billed_bytes(&led, CULSE_BILL_MAX) == 700ULL);
    /* Lifetime totals take the same deltas */
    assert(led.total_rx == 700ULL && led.total_tx == 500ULL);

    /* A cycle rollover zeroes the cycle pair; the lifetime pair keeps counting through it */
    culse_traffic_ledger_t roll = led;
    int64_t next_cycle = now + 40LL * 86400LL;
    culse_ledger_apply_sample(&roll, next_cycle, 1U, "boot-2", 0x1111ULL, 250ULL, 220ULL);
    assert(roll.cycle_key != led.cycle_key);
    assert(roll.rx_bytes == 0ULL && roll.tx_bytes == 0ULL);
    assert(roll.total_rx == 800ULL && roll.total_tx == 600ULL);
    culse_ledger_apply_sample(&roll, next_cycle + 10, 1U, "boot-2", 0x1111ULL, 300ULL, 250ULL);
    assert(roll.rx_bytes == 50ULL && roll.tx_bytes == 30ULL);
    assert(roll.total_rx == 850ULL && roll.total_tx == 630ULL);
    /* A reboot or an interface change contributes nothing to either pair */
    culse_ledger_apply_sample(&roll, next_cycle + 20, 1U, "boot-3", 0x1111ULL, 9000ULL, 9000ULL);
    culse_ledger_apply_sample(&roll, next_cycle + 30, 1U, "boot-3", 0x2222ULL, 9500ULL, 9500ULL);
    assert(roll.rx_bytes == 50ULL && roll.total_rx == 850ULL && roll.total_tx == 630ULL);
    /* The two admin corrections are independent of each other */
    culse_ledger_set_usage(&roll, "at-vie", next_cycle + 40, 1U, 7ULL, 9ULL);
    assert(roll.rx_bytes == 7ULL && roll.tx_bytes == 9ULL && roll.total_rx == 850ULL && roll.total_tx == 630ULL);
    culse_ledger_set_total(&roll, "at-vie", 123456789012ULL, 98765432109ULL);
    assert(roll.rx_bytes == 7ULL && roll.tx_bytes == 9ULL);
    assert(roll.total_rx == 123456789012ULL && roll.total_tx == 98765432109ULL);
    culse_ledger_apply_sample(&roll, next_cycle + 50, 1U, "boot-3", 0x2222ULL, 9600ULL, 9700ULL);
    assert(roll.rx_bytes == 107ULL && roll.total_rx == 123456789112ULL && roll.total_tx == 98765432309ULL);

    assert(culse_storage_flush_batch(db, rows, 3U, NULL, 0U, &led, 1U) == CULSE_OK);
    assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK);

    culse_hist_point_t pts[64];
    size_t cnt = 0;
    assert(culse_storage_query_metrics(db, "at-vie", "1h", now, pts, 64U, &cnt) == CULSE_OK);
    assert(cnt == 1U && pts[0].cpu_avg == 250U);

    assert(culse_storage_query_metrics(db, "at-vie", "1y", now, pts, 64U, &cnt) == CULSE_OK);
    assert(cnt == 2U); /* 400d row pruned; 10d and 10m rows preserved in 1h tier */

    culse_traffic_ledger_t loaded;
    assert(culse_storage_load_ledger(db, "at-vie", &loaded) == true);
    assert(loaded.rx_bytes == 700ULL && loaded.tx_bytes == 500ULL);
    assert(loaded.total_rx == 700ULL && loaded.total_tx == 500ULL);

    /* Totals persist independently of the cycle pair */
    assert(culse_storage_flush_batch(db, NULL, 0U, NULL, 0U, &roll, 1U) == CULSE_OK);
    assert(culse_storage_load_ledger(db, "at-vie", &loaded) == true);
    assert(loaded.rx_bytes == 107ULL && loaded.cycle_key == roll.cycle_key);
    assert(loaded.total_rx == 123456789112ULL && loaded.total_tx == 98765432309ULL);

    /* Hot backup */
    assert(culse_storage_backup(db, bak_path) == CULSE_OK);
    struct stat st;
    assert(stat(bak_path, &st) == 0 && st.st_size > 0);

    culse_storage_close(db);
    (void)unlink(db_path);
    char wal[140], shm[140];
    (void)snprintf(wal, sizeof(wal), "%s-wal", db_path);
    (void)snprintf(shm, sizeof(shm), "%s-shm", db_path);
    (void)unlink(wal);
    (void)unlink(shm);
    (void)unlink(bak_path);

#if CULSE_HAVE_SQLITE3
    /* A database from before lifetime totals: columns are added in place, rows are kept */
    sqlite3 *raw = NULL;
    assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
    assert(sqlite3_exec(raw,
        "CREATE TABLE traffic_ledger ("
        "  node_id TEXT PRIMARY KEY, cycle_key INTEGER NOT NULL,"
        "  rx_bytes INTEGER NOT NULL, tx_bytes INTEGER NOT NULL,"
        "  last_raw_rx INTEGER NOT NULL, last_raw_tx INTEGER NOT NULL,"
        "  boot_id TEXT NOT NULL, iface_hash INTEGER NOT NULL,"
        "  alerted_pct INTEGER NOT NULL DEFAULT 0"
        ") WITHOUT ROWID;"
        "INSERT INTO traffic_ledger VALUES ('old-1', 202612, 111, 222, 5000, 6000, 'boot-x', 77, 50);"
        "INSERT INTO traffic_ledger VALUES ('old-2', 202611, 0, 0, 1, 2, '', 0, 0);",
        NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_close(raw) == SQLITE_OK);

    for (int pass = 0; pass < 2; pass++) { /* the second open finds nothing left to migrate */
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        assert(culse_storage_load_ledger(db, "old-1", &loaded) == true);
        assert(loaded.cycle_key == 202612 && loaded.rx_bytes == 111ULL && loaded.tx_bytes == 222ULL);
        assert(loaded.last_raw_rx == 5000ULL && loaded.last_raw_tx == 6000ULL);
        assert(strcmp(loaded.boot_id, "boot-x") == 0 && loaded.iface_hash == 77ULL && loaded.alerted_pct == 50U);
        /* Seeded from the only history there is: what the running cycle had counted */
        assert(loaded.total_rx == 111ULL + (uint64_t)pass * 1000ULL && loaded.total_tx == 222ULL);
        assert(culse_storage_load_ledger(db, "old-2", &loaded) == true);
        assert(loaded.total_rx == 0ULL && loaded.total_tx == 0ULL);
        if (pass == 0) {
            assert(culse_storage_load_ledger(db, "old-1", &loaded) == true);
            loaded.total_rx += 1000ULL;
            assert(culse_storage_flush_batch(db, NULL, 0U, NULL, 0U, &loaded, 1U) == CULSE_OK);
        }
        culse_storage_close(db);
    }
    (void)unlink(db_path);
    (void)unlink(wal);
    (void)unlink(shm);
#endif
}

static void test_config_tables(void) {
    char db_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_cfgdb_%ld.db", (long)getpid());
    unlink_db(db_path);

    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    /* The file holds private remarks and webhook URLs: owner only, whatever the umask says */
    struct stat sb;
    assert(stat(db_path, &sb) == 0 && (sb.st_mode & 0777) == 0600);

    /* A new database has nothing stored and reads back as plain defaults: no targets, no nodes */
    culse_config_t *cfg = calloc(1U, sizeof(*cfg));
    culse_config_t *got = calloc(1U, sizeof(*got));
    assert(cfg != NULL && got != NULL);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK);
    assert(got->node_count == 0U && got->ping_count == 0U && strcmp(got->site_title, "culse") == 0);

    culse_config_init_defaults(cfg);
    strcpy(cfg->listen_addr, "0.0.0.0");
    cfg->listen_port = 9000U;
    strcpy(cfg->sqlite_path, db_path);
    strcpy(cfg->site_title, "culse-lab");
    cfg->theme = CULSE_THEME_DARK;
    cfg->globe_default_open = false;
    strcpy(cfg->mmdb_url, "https://dl.example.org/geo/GeoLite2-City.mmdb?sig=a%2Fb==&v=1;x#frag");
    cfg->offline_grace_sec = 300U;
    cfg->traffic_warn_pct = 0U; /* off */
    cfg->expiry_warn_days = 30U;
    strcpy(cfg->telegram_chat_id, "-100123456");
    strcpy(cfg->webhook_url, "https://hooks.example/culse?k='quoted'");

    cfg->ping_count = 3U;
    cfg->pings[0] = (culse_ping_cfg_t){ .id = 7U, .name = "CU", .host = "210.21.196.6", .port = 443U, .interval_sec = 30U, .enabled = true };
    cfg->pings[1] = (culse_ping_cfg_t){ .id = 2U, .name = "CT", .host = "202.96.209.133", .port = 80U, .interval_sec = 60U, .enabled = false };
    cfg->pings[2] = (culse_ping_cfg_t){ .id = 5U, .name = "CM", .host = "211.136.192.6", .port = 8443U, .interval_sec = 5U, .enabled = true };

    cfg->node_count = 3U;
    culse_node_cfg_t *n = &cfg->nodes[0];
    culse_node_cfg_init(n, "zz-last");
    strcpy(n->name, "Netcup VIE \"quoted\"; DROP TABLE nodes;--");
    n->priority = 100;
    strcpy(n->region, "AT");
    n->lat = 48.2082;
    n->lon = 16.3738;
    n->has_coords = true;
    n->billing_mode = CULSE_BILL_MAX;
    n->traffic_quota_gb = 4096U;
    n->reset_day = 15U;
    n->price = 719.4;
    strcpy(n->currency, "EUR");
    n->bill_cycle = CULSE_CYCLE_YEAR;
    strcpy(n->expires_at, "2027-03-31");
    strcpy(n->public_remark, "edge");
    strcpy(n->private_remark, "contract 42");
    n = &cfg->nodes[1];
    culse_node_cfg_init(n, "aa-first");
    n->priority = -5;
    n->hidden = true;
    n->auto_renew = false;
    n->billing_mode = CULSE_BILL_OUTBOUND;
    culse_node_cfg_init(&cfg->nodes[2], "mm-mid");

    assert(culse_storage_settings_save(db, cfg) == CULSE_OK);
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);
    for (size_t i = 0; i < cfg->node_count; i++) {
        assert(culse_storage_node_save(db, &cfg->nodes[i], NULL) == CULSE_OK);
    }
    culse_storage_close(db);

    /* A legacy database loses world access on reopen without losing its data. */
    assert(chmod(db_path, 0644) == 0);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(stat(db_path, &sb) == 0 && (sb.st_mode & 0777) == 0640);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK);
    assert(strcmp(got->listen_addr, "127.0.0.1") == 0 && got->listen_port == 28080U);
    assert(strcmp(got->sqlite_path, "/var/lib/culse/culse.db") == 0);
    assert(strcmp(got->site_title, "culse-lab") == 0 && got->theme == CULSE_THEME_DARK && !got->globe_default_open);
    assert(strcmp(got->mmdb_url, cfg->mmdb_url) == 0);
    assert(got->offline_grace_sec == 300U && got->traffic_warn_pct == 0U && got->expiry_warn_days == 30U);
    assert(strcmp(got->telegram_chat_id, "-100123456") == 0 && strcmp(got->webhook_url, cfg->webhook_url) == 0);
    assert(got->ping_count == 3U);
    assert(got->pings[0].id == 7U && got->pings[1].id == 2U && got->pings[2].id == 5U);
    assert(strcmp(got->pings[1].host, "202.96.209.133") == 0 && got->pings[1].port == 80U);
    assert(got->pings[1].interval_sec == 60U && !got->pings[1].enabled && got->pings[2].enabled);
    assert(got->node_count == 3U);
    assert(strcmp(got->nodes[0].id, "zz-last") == 0 && strcmp(got->nodes[1].id, "aa-first") == 0);
    assert(strcmp(got->nodes[2].id, "mm-mid") == 0);
    n = &got->nodes[0];
    assert(strcmp(n->name, cfg->nodes[0].name) == 0 && n->priority == 100 && !n->hidden);
    assert(strcmp(n->region, "AT") == 0 && n->has_coords && n->lat > 48.2 && n->lat < 48.21 && n->lon > 16.37);
    assert(n->billing_mode == CULSE_BILL_MAX && n->traffic_quota_gb == 4096U && n->reset_day == 15U);
    assert(n->price > 719.39 && n->price < 719.41 && strcmp(n->currency, "EUR") == 0);
    assert(n->bill_cycle == CULSE_CYCLE_YEAR && strcmp(n->expires_at, "2027-03-31") == 0 && n->auto_renew);
    assert(strcmp(n->public_remark, "edge") == 0 && strcmp(n->private_remark, "contract 42") == 0);
    n = &got->nodes[1];
    assert(n->priority == -5 && n->hidden && !n->auto_renew && n->billing_mode == CULSE_BILL_OUTBOUND);
    assert(n->region[0] == '\0' && !n->has_coords);
    assert(got->nodes[2].priority == 0 && got->nodes[2].auto_renew && strcmp(got->nodes[2].currency, "USD") == 0);

    /* One node, one statement: an update keeps its place, a new node goes to the end, a delete is a delete */
    culse_node_cfg_t edit = got->nodes[0];
    edit.priority = 9999;
    strcpy(edit.region, "DE");
    edit.has_coords = false;
    strcpy(edit.expires_at, "2028-03-31");
    assert(culse_storage_node_save(db, &edit, NULL) == CULSE_OK);
    culse_node_cfg_t added;
    culse_node_cfg_init(&added, "bb-new");
    added.priority = 3;
    assert(culse_storage_node_save(db, &added, NULL) == CULSE_OK);
    assert(culse_storage_node_delete(db, "aa-first") == CULSE_OK);
    assert(culse_storage_node_delete(db, "never-there") == CULSE_OK);
    culse_node_cfg_t blank;
    memset(&blank, 0, sizeof(blank));
    assert(culse_storage_node_save(db, &blank, NULL) == CULSE_ERR_INVAL);

    /* Settings and targets are each replaced on their own */
    strcpy(cfg->site_title, "renamed");
    cfg->traffic_warn_pct = 95U;
    cfg->mmdb_url[0] = '\0';
    assert(culse_storage_settings_save(db, cfg) == CULSE_OK);
    cfg->ping_count = 1U;
    cfg->pings[0] = (culse_ping_cfg_t){ .id = 9U, .name = "only", .host = "9.9.9.9", .port = 53U, .interval_sec = 10U, .enabled = true };
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);

    /* The configuration writes sit next to the batched metrics without disturbing them */
    culse_metric_row_t row;
    memset(&row, 0, sizeof(row));
    strcpy(row.node_id, "zz-last");
    row.ts = 1796470000LL;
    row.cpu_permille = 100U;
    assert(culse_storage_flush_batch(db, &row, 1U, NULL, 0U, NULL, 0U) == CULSE_OK);
    culse_storage_close(db);

    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK);
    assert(strcmp(got->site_title, "renamed") == 0 && got->traffic_warn_pct == 95U && got->mmdb_url[0] == '\0');
    assert(got->theme == CULSE_THEME_DARK && got->offline_grace_sec == 300U);
    assert(got->ping_count == 1U && got->pings[0].id == 9U && got->pings[0].port == 53U);
    assert(got->node_count == 3U);
    assert(strcmp(got->nodes[0].id, "zz-last") == 0 && strcmp(got->nodes[1].id, "mm-mid") == 0);
    assert(strcmp(got->nodes[2].id, "bb-new") == 0 && got->nodes[2].priority == 3);
    assert(got->nodes[0].priority == 9999 && strcmp(got->nodes[0].region, "DE") == 0 && !got->nodes[0].has_coords);
    assert(strcmp(got->nodes[0].expires_at, "2028-03-31") == 0 && strcmp(got->nodes[0].private_remark, "contract 42") == 0);
    culse_hist_point_t pts[4];
    size_t cnt = 0;
    assert(culse_storage_query_metrics(db, "zz-last", "1h", 1796470000LL, pts, 4U, &cnt) == CULSE_OK && cnt == 1U);

    /* The hot backup carries the configuration and is as private as the live file */
    char bak_path[160];
    (void)snprintf(bak_path, sizeof(bak_path), "%s.bak", db_path);
    (void)unlink(bak_path);
    assert(culse_storage_backup(db, bak_path) == CULSE_OK);
    assert(stat(bak_path, &sb) == 0 && sb.st_size > 0 && (sb.st_mode & 0777) == 0600);
    culse_storage_close(db);
    load_db_config(bak_path, got);
    assert(strcmp(got->site_title, "renamed") == 0 && got->node_count == 3U && got->ping_count == 1U);
    unlink_db(bak_path);

#if CULSE_HAVE_SQLITE3
    /* A database that only ever held history gains the configuration tables in place, empty */
    unlink_db(db_path);
    sqlite3 *raw = NULL;
    assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
    assert(sqlite3_exec(raw, "CREATE TABLE metrics_1m (node_id TEXT NOT NULL, ts INTEGER NOT NULL, cpu INTEGER NOT NULL,"
                             " mem_pct INTEGER NOT NULL, zram_pct INTEGER NOT NULL, swap_pct INTEGER NOT NULL,"
                             " rx_bps INTEGER NOT NULL, tx_bps INTEGER NOT NULL, load1 INTEGER NOT NULL,"
                             " tcp INTEGER NOT NULL, udp INTEGER NOT NULL, PRIMARY KEY(node_id, ts)) WITHOUT ROWID;"
                             "INSERT INTO metrics_1m VALUES ('old-1', 1796469960, 333, 1, 2, 3, 4, 5, 6, 7, 8);",
                        NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_close(raw) == SQLITE_OK);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK);
    assert(got->node_count == 0U && got->ping_count == 0U && strcmp(got->site_title, "culse") == 0);
    assert(culse_storage_query_metrics(db, "old-1", "1h", 1796470000LL, pts, 4U, &cnt) == CULSE_OK);
    assert(cnt == 1U && pts[0].cpu_avg == 333U);
    assert(culse_storage_node_save(db, &added, NULL) == CULSE_OK);
    assert(culse_storage_config_load(db, got) == CULSE_OK && got->node_count == 1U);
    culse_storage_close(db);
#endif

    free(cfg);
    free(got);
    unlink_db(db_path);
}

#if CULSE_HAVE_SQLITE3
/* The tables exactly as culse 0.1.9 created them (no schema version), with a little of everything */
static const char *const k_v019_db_sql =
    "CREATE TABLE metrics_1m (node_id TEXT NOT NULL, ts INTEGER NOT NULL, cpu INTEGER NOT NULL,"
    " mem_pct INTEGER NOT NULL, zram_pct INTEGER NOT NULL, swap_pct INTEGER NOT NULL,"
    " rx_bps INTEGER NOT NULL, tx_bps INTEGER NOT NULL, load1 INTEGER NOT NULL,"
    " tcp INTEGER NOT NULL, udp INTEGER NOT NULL, PRIMARY KEY(node_id, ts)) WITHOUT ROWID;"
    "CREATE TABLE metrics_10m (node_id TEXT NOT NULL, ts INTEGER NOT NULL,"
    " cpu_avg INTEGER NOT NULL, cpu_min INTEGER NOT NULL, cpu_max INTEGER NOT NULL,"
    " mem_avg INTEGER NOT NULL, mem_min INTEGER NOT NULL, mem_max INTEGER NOT NULL,"
    " zram_avg INTEGER NOT NULL, swap_avg INTEGER NOT NULL, rx_avg INTEGER NOT NULL, rx_max INTEGER NOT NULL,"
    " tx_avg INTEGER NOT NULL, tx_max INTEGER NOT NULL, samples INTEGER NOT NULL,"
    " PRIMARY KEY(node_id, ts)) WITHOUT ROWID;"
    "CREATE TABLE metrics_1h (node_id TEXT NOT NULL, ts INTEGER NOT NULL,"
    " cpu_avg INTEGER NOT NULL, cpu_min INTEGER NOT NULL, cpu_max INTEGER NOT NULL,"
    " mem_avg INTEGER NOT NULL, mem_min INTEGER NOT NULL, mem_max INTEGER NOT NULL,"
    " zram_avg INTEGER NOT NULL, swap_avg INTEGER NOT NULL, rx_avg INTEGER NOT NULL, rx_max INTEGER NOT NULL,"
    " tx_avg INTEGER NOT NULL, tx_max INTEGER NOT NULL, samples INTEGER NOT NULL,"
    " PRIMARY KEY(node_id, ts)) WITHOUT ROWID;"
    "CREATE TABLE ping_1m (node_id TEXT NOT NULL, target_id INTEGER NOT NULL, ts INTEGER NOT NULL,"
    " rtt_us INTEGER NOT NULL, ok INTEGER NOT NULL, PRIMARY KEY(node_id, target_id, ts)) WITHOUT ROWID;"
    "CREATE TABLE ping_1h (node_id TEXT NOT NULL, target_id INTEGER NOT NULL, ts INTEGER NOT NULL,"
    " rtt_avg INTEGER NOT NULL, rtt_min INTEGER NOT NULL, rtt_max INTEGER NOT NULL,"
    " loss_permille INTEGER NOT NULL, samples INTEGER NOT NULL,"
    " PRIMARY KEY(node_id, target_id, ts)) WITHOUT ROWID;"
    "CREATE TABLE traffic_ledger (node_id TEXT PRIMARY KEY, cycle_key INTEGER NOT NULL,"
    " rx_bytes INTEGER NOT NULL, tx_bytes INTEGER NOT NULL, last_raw_rx INTEGER NOT NULL,"
    " last_raw_tx INTEGER NOT NULL, boot_id TEXT NOT NULL, iface_hash INTEGER NOT NULL,"
    " alerted_pct INTEGER NOT NULL DEFAULT 0, total_rx INTEGER NOT NULL DEFAULT 0,"
    " total_tx INTEGER NOT NULL DEFAULT 0) WITHOUT ROWID;"
    "CREATE TABLE settings (key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;"
    "CREATE TABLE ping_targets (id INTEGER PRIMARY KEY, pos INTEGER NOT NULL, name TEXT NOT NULL,"
    " host TEXT NOT NULL, port INTEGER NOT NULL, interval_sec INTEGER NOT NULL DEFAULT 30,"
    " enabled INTEGER NOT NULL DEFAULT 1);"
    "CREATE TABLE nodes (id TEXT PRIMARY KEY, name TEXT NOT NULL, priority INTEGER NOT NULL DEFAULT 0,"
    " hidden INTEGER NOT NULL DEFAULT 0, region TEXT NOT NULL DEFAULT '', lat REAL, lon REAL,"
    " billing_mode TEXT NOT NULL DEFAULT 'both', traffic_quota_gb INTEGER NOT NULL DEFAULT 0,"
    " reset_day INTEGER NOT NULL DEFAULT 1, price REAL NOT NULL DEFAULT 0, currency TEXT NOT NULL DEFAULT 'USD',"
    " bill_cycle TEXT NOT NULL DEFAULT 'month', expires_at TEXT NOT NULL DEFAULT '',"
    " auto_renew INTEGER NOT NULL DEFAULT 1, public_remark TEXT NOT NULL DEFAULT '',"
    " private_remark TEXT NOT NULL DEFAULT '', token_hash BLOB);"
    "INSERT INTO settings VALUES ('site_title','old-lab');"
    "INSERT INTO ping_targets VALUES (1,0,'CU','10.0.0.1',443,30,1);"
    "INSERT INTO nodes (id,name) VALUES ('v19-1','Old Node');"
    "INSERT INTO traffic_ledger VALUES ('v19-1',202612,10,20,30,40,'boot',5,0,11,22);"
    /* minute 1796469960: one sample per row, as 0.1.9 kept it; ping minutes: an answer and a loss */
    "INSERT INTO metrics_1m VALUES ('v19-1',1796469960,400,50,0,0,1000,2000,100,7,8);"
    "INSERT INTO ping_1m VALUES ('v19-1',1,1796469900,30000,1);"
    "INSERT INTO ping_1m VALUES ('v19-1',1,1796469960,0,0);";

static void raw_exec(const char *db_path, const char *sql) {
    sqlite3 *raw = NULL;
    assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
    assert(sqlite3_exec(raw, sql, NULL, NULL, NULL) == SQLITE_OK);
    assert(sqlite3_close(raw) == SQLITE_OK);
}

/* First column of the first row of `sql` as an integer; -1 when there is no row */
static long long raw_int(const char *db_path, const char *sql) {
    sqlite3 *raw = NULL;
    sqlite3_stmt *st = NULL;
    long long v = -1;
    assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
    assert(sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK);
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    assert(sqlite3_close(raw) == SQLITE_OK);
    return v;
}
#endif

/* Every database carries its schema version; older ones are upgraded in place, newer ones refused */
static void test_schema_versions(void) {
#if CULSE_HAVE_SQLITE3
    char db_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_schema_%ld.db", (long)getpid());
    unlink_db(db_path);
    culse_storage_t *db = NULL;
    culse_config_t *got = calloc(1U, sizeof(*got));
    assert(got != NULL);

    /* A new file starts at the current version */
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_storage_close(db);
    assert(raw_int(db_path, "PRAGMA user_version;") == CULSE_STORAGE_SCHEMA_VERSION);
    unlink_db(db_path);

    /* A 0.1.9 database is upgraded once and keeps everything it held */
    raw_exec(db_path, k_v019_db_sql);
    assert(raw_int(db_path, "PRAGMA user_version;") == 0);
    for (int pass = 0; pass < 2; pass++) {
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        culse_config_init_defaults(got);
        assert(culse_storage_config_load(db, got) == CULSE_OK);
        assert(strcmp(got->site_title, "old-lab") == 0 && got->ping_count == 1U && got->node_count == 1U);
        assert(strcmp(got->nodes[0].id, "v19-1") == 0 && strcmp(got->nodes[0].name, "Old Node") == 0);
        culse_traffic_ledger_t lg;
        assert(culse_storage_load_ledger(db, "v19-1", &lg) && lg.rx_bytes == 10U && lg.total_tx == 22U);
        culse_hist_point_t pts[4];
        size_t cnt = 0;
        assert(culse_storage_query_metrics(db, "v19-1", "1h", 1796470000LL, pts, 4U, &cnt) == CULSE_OK);
        assert(cnt == 1U && pts[0].cpu_avg == 400U && pts[0].rx_avg == 1000U);
        culse_storage_close(db);
        assert(raw_int(db_path, "PRAGMA user_version;") == CULSE_STORAGE_SCHEMA_VERSION);
    }

    /* Old minute rows count as one sample, or one probe, each, and later writes add to them */
    assert(raw_int(db_path, "SELECT sent*10+answered FROM ping_1m WHERE ts=1796469900;") == 11);
    assert(raw_int(db_path, "SELECT rtt_lo FROM ping_1m WHERE ts=1796469900;") == 30000);
    assert(raw_int(db_path, "SELECT sent*10+answered FROM ping_1m WHERE ts=1796469960;") == 10);
    assert(raw_int(db_path, "SELECT samples FROM metrics_1m;") == 1);
    {
        culse_ping_row_t pr;
        memset(&pr, 0, sizeof(pr));
        strcpy(pr.node_id, "v19-1");
        pr.target_id = 1U;
        pr.ts = 1796469990LL;
        pr.rtt_us = 50000U;
        pr.ok = 1U;
        culse_metric_row_t mr;
        memset(&mr, 0, sizeof(mr));
        strcpy(mr.node_id, "v19-1");
        mr.ts = 1796469999LL;
        mr.cpu_permille = 800U;
        mr.samples = 3U;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        assert(culse_storage_flush_batch(db, &mr, 1U, &pr, 1U, NULL, 0U) == CULSE_OK);
        culse_ping_point_t pp[4];
        culse_hist_point_t hp[64];
        size_t cnt = 0;
        assert(culse_storage_query_ping(db, "v19-1", "1h", 1796470000LL, pp, 4U, &cnt) == CULSE_OK && cnt == 2U);
        assert(pp[0].rtt_avg_us == 30000U && pp[0].loss_permille == 0U);
        assert(pp[1].rtt_avg_us == 50000U && pp[1].loss_permille == 500U);
        assert(culse_storage_query_metrics(db, "v19-1", "1h", 1796470000LL, hp, 64U, &cnt) == CULSE_OK && cnt == 1U);
        assert(hp[0].cpu_avg == 700U); /* (400 + 3 x 800) / 4 */
        culse_storage_close(db);
    }

    /* A file from a newer release is refused and left exactly as it was */
    raw_exec(db_path, "PRAGMA user_version=999;");
    db = (culse_storage_t *)1;
    assert(culse_storage_open(db_path, &db) == CULSE_ERR_PROTO && db == NULL);
    assert(raw_int(db_path, "PRAGMA user_version;") == 999);
    assert(raw_int(db_path, "SELECT COUNT(*) FROM nodes;") == 1);

    free(got);
    unlink_db(db_path);
#endif
}

/* The rollup and the prune reach every node and every (node, target) series, however many there are */
static void test_rollup_every_series(void) {
#if CULSE_HAVE_SQLITE3
    char db_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_series_%ld.db", (long)getpid());
    unlink_db(db_path);
    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);

    enum { NODES = CULSE_MAX_NODES + 4 }; /* more than the hub could hold at once */
    int64_t now = 1796472000LL;
    culse_metric_row_t *m = calloc(2U * NODES, sizeof(*m));
    culse_ping_row_t p[6];
    assert(m != NULL);
    memset(p, 0, sizeof(p));
    for (size_t i = 0; i < 2U * NODES; i++) {
        (void)snprintf(m[i].node_id, sizeof(m[i].node_id), "n-%03zu", i / 2U);
        m[i].ts = (i % 2U == 0U) ? now - 1800LL : now - 8LL * 86400LL; /* one recent, one past 7 days */
        m[i].cpu_permille = (uint16_t)(100U + i / 2U);
    }
    for (size_t i = 0; i < 6U; i++) {
        (void)snprintf(p[i].node_id, sizeof(p[i].node_id), "%s", (i / 2U == 0U) ? "a" : (i / 2U == 1U) ? "b" : "c");
        p[i].target_id = (uint16_t)(1U + (i % 2U) * 40000U);
        p[i].ts = now - 1800LL;
        p[i].rtt_us = 1000U * (uint32_t)(i + 1U);
        p[i].ok = 1U;
    }
    assert(culse_storage_flush_batch(db, m, 2U * NODES, p, 6U, NULL, 0U) == CULSE_OK);
    assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK);
    culse_storage_close(db);

    assert(raw_int(db_path, "SELECT COUNT(DISTINCT node_id) FROM metrics_1h;") == NODES);
    assert(raw_int(db_path, "SELECT COUNT(*) FROM metrics_1h;") == 2LL * NODES);
    assert(raw_int(db_path, "SELECT cpu_avg FROM metrics_1h WHERE node_id='n-259' AND ts=1796468400;") == 359);
    assert(raw_int(db_path, "SELECT COUNT(*) FROM metrics_1m;") == NODES); /* the 8-day-old minutes are gone */
    assert(raw_int(db_path, "SELECT COUNT(*) FROM ping_1h;") == 6);
    assert(raw_int(db_path, "SELECT rtt_avg FROM ping_1h WHERE node_id='c' AND target_id=40001;") == 6000);
    free(m);
    unlink_db(db_path);
#endif
}

typedef struct {
    size_t   n;
    int64_t  ts[4];
    uint32_t rtt[4];
    uint8_t  ok[4];
} seen_pings_t;

static void see_ping(const char *node_id, uint16_t target_id, int64_t ts_min, uint32_t rtt_us, uint8_t ok, void *ud) {
    (void)node_id; (void)target_id;
    seen_pings_t *s = ud;
    if (s->n < 4U) {
        s->ts[s->n] = ts_min;
        s->rtt[s->n] = rtt_us;
        s->ok[s->n] = ok;
        s->n++;
    }
}

/* Every write into a minute adds to it: metric means weighted by their samples, ping probes counted */
static void test_minute_merge(void) {
#if CULSE_HAVE_SQLITE3
    char db_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_merge_%ld.db", (long)getpid());
    unlink_db(db_path);
    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    const int64_t now = 1796472000LL, minute = now - 1800LL;

    /* One minute flushed in two parts (the flush is not aligned to minutes), and a minute without a sample count */
    culse_metric_row_t m[3];
    memset(m, 0, sizeof(m));
    for (size_t i = 0; i < 3U; i++) strcpy(m[i].node_id, "mm-1");
    m[0].ts = minute + 5;  m[0].cpu_permille = 100U; m[0].rx_bps = 1000U; m[0].tcp_conns = 10U; m[0].samples = 1U;
    m[1].ts = minute + 50; m[1].cpu_permille = 200U; m[1].rx_bps = 2000U; m[1].tcp_conns = 40U; m[1].samples = 2U;
    m[2].ts = minute + 60; m[2].cpu_permille = 900U;
    for (size_t i = 0; i < 3U; i++) assert(culse_storage_flush_batch(db, &m[i], 1U, NULL, 0U, NULL, 0U) == CULSE_OK);

    /* Probes of one target: an answer and a loss, then a second answer in a later flush; then a minute of losses */
    culse_ping_row_t p[5];
    memset(p, 0, sizeof(p));
    for (size_t i = 0; i < 5U; i++) {
        strcpy(p[i].node_id, "mm-1");
        p[i].target_id = 3U;
        p[i].ts = (i < 3U) ? minute + 1 + (int64_t)i * 20 : minute + 61 + (int64_t)i;
    }
    p[0].ok = 1U; p[0].rtt_us = 10000U;
    p[1].ok = 0U; p[1].rtt_us = 0U;
    p[2].ok = 1U; p[2].rtt_us = 30000U;
    assert(culse_storage_flush_batch(db, NULL, 0U, p, 2U, NULL, 0U) == CULSE_OK);
    assert(culse_storage_flush_batch(db, NULL, 0U, &p[2], 3U, NULL, 0U) == CULSE_OK);

    culse_hist_point_t hp[64]; /* 64 points over an hour: one per minute */
    size_t cnt = 0;
    assert(culse_storage_query_metrics(db, "mm-1", "1h", now, hp, 64U, &cnt) == CULSE_OK && cnt == 2U);
    assert(hp[0].ts == minute && hp[0].cpu_avg == 167U && hp[0].rx_avg == 1667U); /* (100 + 2 x 200) / 3, rounded */
    assert(hp[1].cpu_avg == 900U);
    assert(raw_int(db_path, "SELECT samples FROM metrics_1m WHERE node_id='mm-1' AND ts=1796470200;") == 3);
    assert(raw_int(db_path, "SELECT tcp FROM metrics_1m WHERE node_id='mm-1' AND ts=1796470200;") == 30);

    culse_ping_point_t pp[8];
    assert(culse_storage_query_ping(db, "mm-1", "1h", now, pp, 8U, &cnt) == CULSE_OK && cnt == 2U);
    assert(pp[0].ts == minute && pp[0].rtt_avg_us == 20000U && pp[0].rtt_min_us == 10000U && pp[0].rtt_max_us == 30000U);
    assert(pp[0].loss_permille == 333U);
    assert(pp[1].ts == minute + 60 && pp[1].loss_permille == 1000U && pp[1].rtt_avg_us == 0U && pp[1].rtt_max_us == 0U);

    /* The live strip is seeded with each minute's latest probe */
    seen_pings_t seen;
    memset(&seen, 0, sizeof(seen));
    assert(culse_storage_load_recent_pings(db, "mm-1", 3U, 4U, see_ping, &seen) == CULSE_OK && seen.n == 2U);
    assert(seen.ts[0] == minute && seen.ok[0] == 1U && seen.rtt[0] == 30000U && seen.ok[1] == 0U);

    /* The coarser tiers weigh by the same counts */
    assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK);
    assert(raw_int(db_path, "SELECT cpu_avg FROM metrics_10m WHERE node_id='mm-1';") == 350); /* (167 x 3 + 900) / 4 */
    assert(raw_int(db_path, "SELECT samples FROM metrics_10m WHERE node_id='mm-1';") == 4);
    assert(culse_storage_query_ping(db, "mm-1", "7d", now, pp, 8U, &cnt) == CULSE_OK && cnt == 1U);
    assert(pp[0].rtt_avg_us == 20000U && pp[0].rtt_min_us == 10000U && pp[0].rtt_max_us == 30000U);
    assert(pp[0].loss_permille == 600U); /* 3 of 5 probes lost */

    culse_storage_close(db);
    unlink_db(db_path);
#endif
}

/* The rollup works in bounded steps and resumes after a restart where it stopped, not from the start */
static void test_rollup_resumes(void) {
#if CULSE_HAVE_SQLITE3
    char db_path[128];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_resume_%ld.db", (long)getpid());
    unlink_db(db_path);
    culse_storage_t *db = NULL;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_last_rollup_utc(db) == 0);
    const int64_t now = 1796472000LL + 1234LL, hour = 1796472000LL;
    culse_metric_row_t m[3];
    memset(m, 0, sizeof(m));
    for (size_t i = 0; i < 3U; i++) strcpy(m[i].node_id, "rs-1");
    m[0].ts = now - 10LL * 86400LL; m[0].cpu_permille = 100U;
    m[1].ts = now - 1800LL;         m[1].cpu_permille = 300U;
    m[2].ts = now + 1800LL;         m[2].cpu_permille = 500U; /* written later, see below */
    assert(culse_storage_flush_batch(db, m, 2U, NULL, 0U, NULL, 0U) == CULSE_OK);

    /* The first run reaches 30 days back, three hours per step: 240 steps, then the last hours */
    bool more = false;
    size_t steps = 0;
    do {
        assert(culse_storage_rollup_step(db, now, &more) == CULSE_OK);
        if (++steps == 1U) assert(more && raw_int(db_path, "SELECT COUNT(*) FROM metrics_10m;") == 0);
    } while (more && steps < 1000U);
    assert(steps == 241U && culse_storage_last_rollup_utc(db) == now);
    assert(raw_int(db_path, "SELECT COUNT(*) FROM metrics_1h;") == 2);
    culse_storage_close(db);
    assert(raw_int(db_path, "SELECT value FROM settings WHERE key='rollup_from';") == hour - 3600LL);
    assert(raw_int(db_path, "SELECT value FROM settings WHERE key='rollup_at';") == now);

    /* After a restart only the last hours are done again: the old hour, tampered with here, is left alone */
    raw_exec(db_path, "UPDATE metrics_10m SET cpu_avg=999 WHERE ts<1796000000;"
                      "DELETE FROM metrics_1h WHERE ts<1796000000;");
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_last_rollup_utc(db) == now);
    assert(culse_storage_flush_batch(db, &m[2], 1U, NULL, 0U, NULL, 0U) == CULSE_OK);
    assert(culse_storage_rollup_step(db, now + 3600LL, &more) == CULSE_OK && !more);
    assert(raw_int(db_path, "SELECT COUNT(*) FROM metrics_1h WHERE ts<1796000000;") == 0);
    assert(raw_int(db_path, "SELECT cpu_avg FROM metrics_1h WHERE ts=1796472000;") == 500);

    /* A clock that went back finishes in one step too */
    assert(culse_storage_rollup_step(db, now - 86400LL, &more) == CULSE_OK && !more);
    culse_storage_close(db);
    unlink_db(db_path);
#endif
}

#if CULSE_HAVE_SQLITE3
/* Finds "<db_path>.corrupt-<ts>" left by the last open; removes every such file (and its -wal/-shm) when asked */
static bool find_aside(const char *db_path, char *out, size_t cap, bool remove_all) {
    const char *slash = strrchr(db_path, '/');
    char dir[128], prefix[160];
    (void)snprintf(dir, sizeof(dir), "%.*s", (int)(slash - db_path), db_path);
    (void)snprintf(prefix, sizeof(prefix), "%s.corrupt-", slash + 1);
    bool found = false;
    DIR *d = opendir(dir);
    assert(d != NULL);
    for (struct dirent *e = readdir(d); e != NULL; e = readdir(d)) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) != 0) continue;
        char full[sizeof(dir) + sizeof(e->d_name) + 1U];
        (void)snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (remove_all) {
            (void)unlink(full);
        } else if (strchr(e->d_name + strlen(prefix), '-') == NULL) {
            (void)snprintf(out, cap, "%s", full);
            found = true;
        }
    }
    closedir(d);
    return found;
}
#endif

/* A damaged database is moved aside, kept intact, and the hub starts with an empty one instead of failing */
static void test_damaged_db_moved_aside(void) {
#if CULSE_HAVE_SQLITE3
    char db_path[128], aside[400];
    (void)snprintf(db_path, sizeof(db_path), "/tmp/culse_damaged_%ld.db", (long)getpid());
    unlink_db(db_path);
    (void)find_aside(db_path, NULL, 0U, true);
    culse_storage_t *db = NULL;
    culse_config_t *got = calloc(1U, sizeof(*got));
    assert(got != NULL);

    /* 1. Not a database at all */
    FILE *fp = fopen(db_path, "wb");
    assert(fp != NULL);
    for (int i = 0; i < 8192; i++) fputc('x', fp);
    assert(fclose(fp) == 0);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK && got->node_count == 0U);
    culse_storage_close(db);
    assert(find_aside(db_path, aside, sizeof(aside), false));
    struct stat sb;
    assert(stat(aside, &sb) == 0 && sb.st_size == 8192);
    assert(stat(db_path, &sb) == 0 && (sb.st_mode & 0777) == 0600);
    assert(raw_int(db_path, "PRAGMA user_version;") == CULSE_STORAGE_SCHEMA_VERSION);
    (void)find_aside(db_path, NULL, 0U, true);

    /* 2. A real database whose header survived but whose pages did not */
    culse_node_cfg_t nd;
    culse_node_cfg_init(&nd, "dmg-1");
    culse_metric_row_t *rows = calloc(2000U, sizeof(*rows));
    assert(rows != NULL);
    for (size_t i = 0; i < 2000U; i++) {
        strcpy(rows[i].node_id, "dmg-1");
        rows[i].ts = 1796000000LL + (int64_t)i * 60LL;
        rows[i].cpu_permille = (uint16_t)i;
    }
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_node_save(db, &nd, NULL) == CULSE_OK);
    assert(culse_storage_flush_batch(db, rows, 2000U, NULL, 0U, NULL, 0U) == CULSE_OK);
    culse_storage_close(db); /* the last close checkpoints the WAL into the file */
    free(rows);
    assert(stat(db_path, &sb) == 0 && sb.st_size > 16 * 4096);
    int fd = open(db_path, O_WRONLY);
    assert(fd >= 0);
    uint8_t junk[4096];
    memset(junk, 0xA5, sizeof(junk));
    for (off_t off = 2 * 4096; off + 4096 <= sb.st_size; off += 4096) {
        assert(pwrite(fd, junk, sizeof(junk), off) == (ssize_t)sizeof(junk));
    }
    close(fd);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_config_init_defaults(got);
    assert(culse_storage_config_load(db, got) == CULSE_OK && got->node_count == 0U);
    assert(culse_storage_node_save(db, &nd, NULL) == CULSE_OK); /* and it works */
    culse_storage_close(db);
    assert(find_aside(db_path, aside, sizeof(aside), false));
    assert(stat(aside, &sb) == 0 && sb.st_size > 16 * 4096);

    /* 3. A healthy file is left where it is */
    (void)find_aside(db_path, NULL, 0U, true);
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_storage_close(db);
    assert(!find_aside(db_path, aside, sizeof(aside), false));
    assert(raw_int(db_path, "SELECT COUNT(*) FROM nodes;") == 1);

    free(got);
    unlink_db(db_path);
#endif
}

/* Takes one connection, reads the ClientHello and answers it with plain HTTP */
static void *junk_tls_peer(void *arg) {
    int fd = accept(*(int *)arg, NULL, NULL);
    if (fd >= 0) {
        static const char junk[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
        char hello[1024];
        (void)recv(fd, hello, sizeof(hello), 0);
        (void)send(fd, junk, sizeof(junk) - 1U, MSG_NOSIGNAL);
        close(fd);
    }
    return NULL;
}

/* A peer that does not speak TLS fails the handshake and the connection is torn down cleanly */
static void test_tls_handshake_failure(void) {
    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(lfd >= 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t slen = sizeof(sa);
    assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(lfd, 1) == 0);
    assert(getsockname(lfd, (struct sockaddr *)&sa, &slen) == 0);
    pthread_t th;
    assert(pthread_create(&th, NULL, junk_tls_peer, &lfd) == 0);

    culse_conn_t *c = NULL;
    culse_err_t err = culse_conn_connect("127.0.0.1", ntohs(sa.sin_port), true, 3000U, &c);
    assert(c == NULL);
#if CULSE_HAVE_MBEDTLS
    /* Without a CA bundle the client gives up before it connects */
    bool have_ca = access("/etc/ssl/certs/ca-certificates.crt", R_OK) == 0 ||
                   access("/etc/ssl/cert.pem", R_OK) == 0 ||
                   access("/etc/pki/tls/certs/ca-bundle.crt", R_OK) == 0;
    assert(err == (have_ca ? CULSE_ERR_AUTH : CULSE_ERR_IO));
#else
    assert(err == CULSE_ERR_UNSUPPORTED);
#endif
    (void)shutdown(lfd, SHUT_RDWR); /* wakes the peer if nothing ever connected */
    assert(pthread_join(th, NULL) == 0);
    close(lfd);
}

/* HTTP helper for real Hub E2E test */
static int http_call(uint16_t port, const char *method, const char *path,
                     const char *cookie, const char *body,
                     char *out_resp, size_t out_cap, char *out_cookie, size_t ck_cap) {
    culse_conn_t *c = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 3000U, &c) == CULSE_OK);

    size_t blen = body ? strlen(body) : 0U;
    char req[1024];
    int rn = snprintf(req, sizeof(req),
                      "%s %s HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%u\r\n"
                      "%s%s%s"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      method, path, port,
                      (cookie && cookie[0]) ? "Cookie: culse_sid=" : "",
                      (cookie && cookie[0]) ? cookie : "",
                      (cookie && cookie[0]) ? "\r\n" : "",
                      blen);
    assert(culse_conn_write_all(c, (const uint8_t *)req, (size_t)rn) == CULSE_OK);
    if (blen > 0U) {
        assert(culse_conn_write_all(c, (const uint8_t *)body, blen) == CULSE_OK);
    }

    size_t got = 0;
    while (got + 1U < out_cap) {
        ssize_t n = culse_conn_read(c, (uint8_t *)out_resp + got, out_cap - 1U - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out_resp[got] = '\0';
    culse_conn_close(c);

    culse_http_resp_t hr;
    assert(culse_http_parse_response(out_resp, got, &hr) == 0);
    if (out_cookie && ck_cap > 0U) {
        out_cookie[0] = '\0';
        const char *sc = NULL;
        size_t sclen = 0;
        if (culse_http_header_get(hr.headers, hr.num_headers, "Set-Cookie", &sc, &sclen)) {
            const char *eq = memchr(sc, '=', sclen);
            if (eq != NULL) {
                const char *v = eq + 1;
                const char *semi = memchr(v, ';', (size_t)((sc + sclen) - v));
                size_t vl = semi ? (size_t)(semi - v) : (size_t)((sc + sclen) - v);
                if (vl < ck_cap) {
                    memcpy(out_cookie, v, vl);
                    out_cookie[vl] = '\0';
                }
            }
        }
    }
    memmove(out_resp, out_resp + hr.head_len, got - hr.head_len + 1U);
    return hr.status_code;
}

typedef struct {
    culse_hub_t          *hub;
    volatile sig_atomic_t stop;
} hub_run_ctx_t;

static void *hub_thread_fn(void *arg) {
    hub_run_ctx_t *ctx = (hub_run_ctx_t *)arg;
    culse_hub_run(ctx->hub, &ctx->stop);
    return NULL;
}

typedef struct {
    char                  url[128];
    char                  token[128];
    volatile sig_atomic_t stop;
} agent_run_ctx_t;

static void *agent_thread_fn(void *arg) {
    agent_run_ctx_t *ctx = (agent_run_ctx_t *)arg;
    culse_agent_opts_t opts = {
        .hub_url = ctx->url,
        .token = ctx->token,
        .report_interval_ms = 500U,
        .keepalive_ms = 10000U,
        .connect_timeout_ms = 3000U
    };
    (void)culse_agent_run_session(&opts, &ctx->stop);
    return NULL;
}

typedef struct {
    size_t  n;
    char    id[8][32];
    uint8_t hash[8][CULSE_HASH_BYTES];
} seen_tokens_t;

static void see_token(const char *node_id, const uint8_t *token_hash, void *ud) {
    seen_tokens_t *s = ud;
    assert(s->n < 8U);
    (void)snprintf(s->id[s->n], sizeof(s->id[s->n]), "%s", node_id);
    memcpy(s->hash[s->n], token_hash, CULSE_HASH_BYTES);
    s->n++;
}

static size_t count_metrics(culse_storage_t *db, const char *node_id, int64_t now) {
    culse_hist_point_t pts[8];
    size_t cnt = 0;
    assert(culse_storage_query_metrics(db, node_id, "1h", now, pts, 8U, &cnt) == CULSE_OK);
    return cnt;
}

static size_t count_pings(culse_storage_t *db, const char *node_id, int64_t now, uint16_t target_id) {
    culse_ping_point_t pts[16];
    size_t cnt = 0, hit = 0;
    assert(culse_storage_query_ping(db, node_id, "1h", now, pts, 16U, &cnt) == CULSE_OK);
    for (size_t i = 0; i < cnt; i++) {
        if (pts[i].target_id == target_id) hit++;
    }
    return hit;
}

/*
 * A node and the hash of its token are one row. Deleting the node deletes everything recorded
 * under its id, removing a TCPing target deletes that target's history, and a secrets file from
 * a hub that kept the hashes there is emptied into the table at start.
 */
static void test_node_tokens_and_cleanup(void) {
#if CULSE_HAVE_SQLITE3
    char ini_path[128], sec_path[128], db_path[128];
    long pid = (long)getpid();
    (void)snprintf(ini_path, sizeof(ini_path), "/tmp/culse_tok_%ld.ini", pid);
    (void)snprintf(sec_path, sizeof(sec_path), "/tmp/culse_tok_sec_%ld.ini", pid);
    (void)snprintf(db_path,  sizeof(db_path),  "/tmp/culse_tok_%ld.db", pid);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);

    const int64_t now = 1796470000LL;
    culse_storage_t *db = NULL;

    /* A nodes table from before the column existed gets it on open and keeps its rows */
    {
        sqlite3 *raw = NULL;
        assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
        assert(sqlite3_exec(raw,
            "CREATE TABLE nodes (id TEXT PRIMARY KEY, name TEXT NOT NULL, priority INTEGER NOT NULL DEFAULT 0,"
            " hidden INTEGER NOT NULL DEFAULT 0, region TEXT NOT NULL DEFAULT '', lat REAL, lon REAL,"
            " billing_mode TEXT NOT NULL DEFAULT 'both', traffic_quota_gb INTEGER NOT NULL DEFAULT 0,"
            " reset_day INTEGER NOT NULL DEFAULT 1, price REAL NOT NULL DEFAULT 0, currency TEXT NOT NULL DEFAULT 'USD',"
            " bill_cycle TEXT NOT NULL DEFAULT 'month', expires_at TEXT NOT NULL DEFAULT '',"
            " auto_renew INTEGER NOT NULL DEFAULT 1, public_remark TEXT NOT NULL DEFAULT '',"
            " private_remark TEXT NOT NULL DEFAULT '');"
            "INSERT INTO nodes (id,name,priority) VALUES ('old-1','Old Row',5);", NULL, NULL, NULL) == SQLITE_OK);
        assert(sqlite3_close(raw) == SQLITE_OK);

        uint8_t h0[CULSE_HASH_BYTES];
        memset(h0, 0x33, sizeof(h0));
        culse_config_t *got = malloc(sizeof(*got));
        assert(got != NULL);
        culse_config_init_defaults(got);
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        assert(culse_storage_config_load(db, got) == CULSE_OK);
        assert(got->node_count == 1U && strcmp(got->nodes[0].name, "Old Row") == 0 && got->nodes[0].priority == 5);
        seen_tokens_t none;
        memset(&none, 0, sizeof(none));
        assert(culse_storage_node_tokens_each(db, see_token, &none) == CULSE_OK && none.n == 0U);
        assert(culse_storage_node_save(db, &got->nodes[0], h0) == CULSE_OK);
        assert(culse_storage_node_tokens_each(db, see_token, &none) == CULSE_OK);
        assert(none.n == 1U && strcmp(none.id[0], "old-1") == 0 && memcmp(none.hash[0], h0, sizeof(h0)) == 0);
        assert(culse_storage_node_delete(db, "old-1") == CULSE_OK);
        culse_storage_close(db);
        free(got);
        unlink_db(db_path);
    }
    assert(culse_storage_open(db_path, &db) == CULSE_OK);

    /* --- the hash travels with the row --- */
    uint8_t h1[CULSE_HASH_BYTES], h2[CULSE_HASH_BYTES];
    memset(h1, 0x11, sizeof(h1));
    memset(h2, 0x22, sizeof(h2));
    culse_node_cfg_t a, b;
    culse_node_cfg_init(&a, "tok-a");
    culse_node_cfg_init(&b, "tok-b");
    assert(culse_storage_node_save(db, &a, h1) == CULSE_OK);
    assert(culse_storage_node_save(db, &b, NULL) == CULSE_OK);
    seen_tokens_t seen;
    memset(&seen, 0, sizeof(seen));
    assert(culse_storage_node_tokens_each(db, see_token, &seen) == CULSE_OK);
    assert(seen.n == 1U && strcmp(seen.id[0], "tok-a") == 0 && memcmp(seen.hash[0], h1, sizeof(h1)) == 0);

    /* Editing a node leaves its token alone; a hash given later is taken */
    a.priority = 7;
    assert(culse_storage_node_save(db, &a, NULL) == CULSE_OK);
    assert(culse_storage_node_save(db, &b, h2) == CULSE_OK);
    memset(&seen, 0, sizeof(seen));
    assert(culse_storage_node_tokens_each(db, see_token, &seen) == CULSE_OK);
    assert(seen.n == 2U && memcmp(seen.hash[0], h1, sizeof(h1)) == 0 && memcmp(seen.hash[1], h2, sizeof(h2)) == 0);

    /* --- history under both nodes: metrics, two TCPing targets, a ledger each --- */
    culse_config_t *cfg = malloc(sizeof(*cfg));
    assert(cfg != NULL);
    culse_config_init_defaults(cfg);
    cfg->ping_count = 2U;
    cfg->pings[0] = (culse_ping_cfg_t){ .id = 1U, .name = "one", .host = "192.0.2.1", .port = 443U, .interval_sec = 30U, .enabled = true };
    cfg->pings[1] = (culse_ping_cfg_t){ .id = 2U, .name = "two", .host = "192.0.2.2", .port = 443U, .interval_sec = 30U, .enabled = true };
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);

    culse_metric_row_t mrows[2];
    memset(mrows, 0, sizeof(mrows));
    strcpy(mrows[0].node_id, "tok-a");
    strcpy(mrows[1].node_id, "tok-b");
    mrows[0].ts = mrows[1].ts = now - 120LL;
    mrows[0].cpu_permille = mrows[1].cpu_permille = 100U;
    culse_ping_row_t prows[4];
    memset(prows, 0, sizeof(prows));
    for (size_t i = 0; i < 4U; i++) {
        strcpy(prows[i].node_id, i < 2U ? "tok-a" : "tok-b");
        prows[i].target_id = (uint16_t)(1U + (i % 2U));
        prows[i].ts = now - 120LL;
        prows[i].rtt_us = 20000U;
        prows[i].ok = 1U;
    }
    culse_traffic_ledger_t ledgers[2];
    memset(ledgers, 0, sizeof(ledgers));
    strcpy(ledgers[0].node_id, "tok-a");
    strcpy(ledgers[1].node_id, "tok-b");
    ledgers[0].rx_bytes = ledgers[1].rx_bytes = 1000U;
    ledgers[0].total_rx = ledgers[1].total_rx = 9000U;
    assert(culse_storage_flush_batch(db, mrows, 2U, prows, 4U, ledgers, 2U) == CULSE_OK);
    assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK); /* fills the 10m and 1h tiers too */

    culse_traffic_ledger_t lg;
    assert(count_metrics(db, "tok-a", now) == 1U && count_metrics(db, "tok-b", now) == 1U);
    assert(count_pings(db, "tok-a", now, 1U) == 1U && count_pings(db, "tok-a", now, 2U) == 1U);
    assert(culse_storage_load_ledger(db, "tok-a", &lg) && lg.total_rx == 9000U);

    /* --- deleting a node takes its token, ledger and history with it, and nobody else's --- */
    assert(culse_storage_node_delete(db, "tok-a") == CULSE_OK);
    assert(count_metrics(db, "tok-a", now) == 0U);
    assert(count_pings(db, "tok-a", now, 1U) == 0U && count_pings(db, "tok-a", now, 2U) == 0U);
    assert(!culse_storage_load_ledger(db, "tok-a", &lg));
    {
        sqlite3 *raw = NULL;
        sqlite3_stmt *st = NULL;
        assert(sqlite3_open(db_path, &raw) == SQLITE_OK);
        static const char *const tables[] = { "nodes WHERE id", "traffic_ledger WHERE node_id", "metrics_1m WHERE node_id",
                                              "metrics_10m WHERE node_id", "metrics_1h WHERE node_id",
                                              "ping_1m WHERE node_id", "ping_1h WHERE node_id" };
        for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++) {
            char sql[128];
            (void)snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s='tok-a';", tables[i]);
            assert(sqlite3_prepare_v2(raw, sql, -1, &st, NULL) == SQLITE_OK);
            assert(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0);
            sqlite3_finalize(st);
        }
        assert(sqlite3_close(raw) == SQLITE_OK);
    }
    assert(count_metrics(db, "tok-b", now) == 1U && count_pings(db, "tok-b", now, 1U) == 1U);
    assert(culse_storage_load_ledger(db, "tok-b", &lg) && lg.total_rx == 9000U);
    memset(&seen, 0, sizeof(seen));
    assert(culse_storage_node_tokens_each(db, see_token, &seen) == CULSE_OK);
    assert(seen.n == 1U && strcmp(seen.id[0], "tok-b") == 0);

    /* A node added again under the same id starts from nothing */
    culse_node_cfg_init(&a, "tok-a");
    assert(culse_storage_node_save(db, &a, h1) == CULSE_OK);
    assert(count_metrics(db, "tok-a", now) == 0U && !culse_storage_load_ledger(db, "tok-a", &lg));
    assert(culse_storage_node_delete(db, "tok-a") == CULSE_OK);

    /* --- a removed TCPing target takes its history; saving the same list again removes nothing --- */
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);
    assert(count_pings(db, "tok-b", now, 1U) == 1U && count_pings(db, "tok-b", now, 2U) == 1U);
    cfg->ping_count = 1U;
    cfg->pings[0] = cfg->pings[1]; /* target 2 stays, target 1 goes */
    assert(culse_storage_pings_save(db, cfg) == CULSE_OK);
    assert(count_pings(db, "tok-b", now, 1U) == 0U && count_pings(db, "tok-b", now, 2U) == 1U);
    assert(culse_storage_node_delete(db, "tok-b") == CULSE_OK);
    culse_storage_close(db);
    free(cfg);

    /*
     * --- a secrets file that still holds node tokens ---
     * "kept-1" has a row already (public, named by the admin); "lost-1" and "lost-2" have none.
     */
    culse_auth_t old;
    culse_auth_init(&old, sec_path);
    old.argon2_mem_kib = 1024U;
    old.argon2_passes = 2U;
    assert(culse_auth_set_password(&old, "tokens-admin-secret") == CULSE_OK);
    char tok_kept[128], tok_lost1[128], tok_lost2[128], nid[32];
    assert(culse_auth_issue_node_token(&old, "kept-1", tok_kept, sizeof(tok_kept)) == CULSE_OK);
    assert(culse_auth_issue_node_token(&old, "lost-1", tok_lost1, sizeof(tok_lost1)) == CULSE_OK);
    assert(culse_auth_issue_node_token(&old, "lost-2", tok_lost2, sizeof(tok_lost2)) == CULSE_OK);
    old.node_tokens_in_file = true; /* what the earlier hub did on every save */
    assert(culse_auth_save(&old) == CULSE_OK);
    static char sec_text[8192];
    (void)slurp(sec_path, sec_text, sizeof(sec_text));
    assert(strstr(sec_text, "node_token.kept-1 = ") != NULL && strstr(sec_text, "node_token.lost-2 = ") != NULL);

    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    culse_node_cfg_t kept;
    culse_node_cfg_init(&kept, "kept-1");
    strcpy(kept.name, "Kept By Admin");
    kept.priority = 12;
    assert(culse_storage_node_save(db, &kept, NULL) == CULSE_OK);
    culse_storage_close(db);
    write_ini(ini_path, db_path, sec_path, NULL);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    const culse_config_t *hc = culse_hub_config(hub);
    assert(hc->node_count == 3U);
    const culse_node_cfg_t *n = cfg_node(hc, "kept-1");
    assert(n != NULL && !n->hidden && n->priority == 12 && strcmp(n->name, "Kept By Admin") == 0);
    n = cfg_node(hc, "lost-1");
    assert(n != NULL && n->hidden && strcmp(n->name, "lost-1") == 0 && n->priority == 0 && n->auto_renew);
    n = cfg_node(hc, "lost-2");
    assert(n != NULL && n->hidden);
    /* Every agent keeps the token it has */
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_kept, nid, sizeof(nid)) && strcmp(nid, "kept-1") == 0);
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_lost1, nid, sizeof(nid)) && strcmp(nid, "lost-1") == 0);
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_lost2, nid, sizeof(nid)) && strcmp(nid, "lost-2") == 0);
    /* The file is left with the credentials that belong in it */
    assert(!culse_hub_auth(hub)->node_tokens_in_file);
    (void)slurp(sec_path, sec_text, sizeof(sec_text));
    assert(strstr(sec_text, "node_token.") == NULL);
    assert(strstr(sec_text, "admin_password_hash = ") != NULL);
    struct stat sb;
    assert(stat(sec_path, &sb) == 0 && (sb.st_mode & 0777) == 0600);
    culse_hub_destroy(hub);

    /* The next start reads the tokens from the table and has nothing left to move */
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    assert(culse_hub_config(hub)->node_count == 3U && cfg_node(culse_hub_config(hub), "lost-1")->hidden);
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_kept, nid, sizeof(nid)));
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_lost1, nid, sizeof(nid)) && strcmp(nid, "lost-1") == 0);
    assert(!culse_auth_verify_node_token(culse_hub_auth(hub), "culse_tk_not-a-token", nid, sizeof(nid)));
    culse_hub_destroy(hub);

    /* A node deleted from the table does not come back: its token is nowhere any more */
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_node_delete(db, "lost-2") == CULSE_OK);
    culse_storage_close(db);
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    assert(culse_hub_config(hub)->node_count == 2U && cfg_node(culse_hub_config(hub), "lost-2") == NULL);
    assert(!culse_auth_verify_node_token(culse_hub_auth(hub), tok_lost2, nid, sizeof(nid)));
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), tok_lost1, nid, sizeof(nid)));
    culse_hub_destroy(hub);

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
#endif
}

static void test_hub_agent_e2e_and_projection(void) {
    char ini_path[128], sec_path[128], db_path[128];
    long pid = (long)getpid();
    (void)snprintf(ini_path, sizeof(ini_path), "/tmp/culse_e2e_%ld.ini", pid);
    (void)snprintf(sec_path, sizeof(sec_path), "/tmp/culse_e2e_sec_%ld.ini", pid);
    (void)snprintf(db_path,  sizeof(db_path),  "/tmp/culse_e2e_%ld.db", pid);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);

    /*
     * Nodes live in the database: this is what the back office stored on an earlier run. The INI
     * still carries a title, an alert threshold, a TCPing target and a node of its own, none of
     * which is ever read.
     */
    write_ini(ini_path, db_path, sec_path,
              "site_title = INI Title\n"
              "\n[alerts]\ntraffic_warn_pct = 70\n"
              "\n[ping.1]\nname = INI Target\nhost = 192.0.2.9\nport = 443\nenabled = false\n"
              "\n[node.ini-only]\nname = INI Node\nregion = CN\n");
    static char ini_before[4096], ini_after[4096];
    size_t ini_len = slurp(ini_path, ini_before, sizeof(ini_before));
    {
        culse_config_t seed;
        culse_config_init_defaults(&seed);
        seed.node_count = 3U;
        culse_node_cfg_t *n = &seed.nodes[0];
        culse_node_cfg_init(n, "pub-1");
        strcpy(n->name, "Public VIE");
        strcpy(n->region, "AT"); /* what the .mmdb answered when this node was last seen */
        n->traffic_quota_gb = 1000U;
        n->price = 7.5;
        strcpy(n->currency, "EUR");
        strcpy(n->expires_at, "2027-01-15");
        n->auto_renew = false;
        strcpy(n->public_remark, "Public EU node");
        strcpy(n->private_remark, "TOP_SECRET_REMARK");
        n = &seed.nodes[1];
        culse_node_cfg_init(n, "priv-1");
        strcpy(n->name, "Hidden Vault");
        strcpy(n->region, "US");
        n->hidden = true;
        n->auto_renew = false;
        strcpy(n->private_remark, "VAULT_SECRET");
        n = &seed.nodes[2];
        culse_node_cfg_init(n, "gone-1");
        strcpy(n->name, "Soon Gone");
        n->hidden = true;
        n->auto_renew = false;
        seed_db_config(db_path, &seed);
    }

    /* One stored minute of history, so the history endpoint has an envelope to show */
    {
        culse_storage_t *seed = NULL;
        assert(culse_storage_open(db_path, &seed) == CULSE_OK);
        culse_metric_row_t mrow;
        memset(&mrow, 0, sizeof(mrow));
        strcpy(mrow.node_id, "pub-1");
        mrow.ts = (int64_t)time(NULL) - 120;
        mrow.cpu_permille = 420U;
        mrow.rx_bps = 5000U;
        culse_ping_row_t prow;
        memset(&prow, 0, sizeof(prow));
        strcpy(prow.node_id, "pub-1");
        prow.target_id = 1U;
        prow.ts = mrow.ts;
        prow.rtt_us = 12000U;
        prow.ok = 1U;
        assert(culse_storage_flush_batch(seed, &mrow, 1U, &prow, 1U, NULL, 0U) == CULSE_OK);
        culse_storage_close(seed);
    }

    assert(setenv("CULSE_ADMIN_PASSWORD", "e2e-admin-secret", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "e2e-admin-secret") == CULSE_OK);
    /* The database is the configuration; what the INI says beyond [hub]'s four keys does not exist */
    assert(culse_hub_config(hub)->node_count == 3U && culse_hub_config(hub)->ping_count == 0U);
    assert(cfg_node(culse_hub_config(hub), "ini-only") == NULL);
    assert(strcmp(culse_hub_config(hub)->site_title, "culse") == 0);
    assert(culse_hub_config(hub)->traffic_warn_pct == 85U);

    char agent_tok[128];
    assert(culse_auth_issue_node_token(culse_hub_auth(hub), "pub-1", agent_tok, sizeof(agent_tok)) == CULSE_OK);

    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    assert(port > 0U);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    agent_run_ctx_t actx;
    memset(&actx, 0, sizeof(actx));
    (void)snprintf(actx.url, sizeof(actx.url), "ws://127.0.0.1:%u/ws/agent", port);
    strcpy(actx.token, agent_tok);
    pthread_t ath;
    assert(pthread_create(&ath, NULL, agent_thread_fn, &actx) == 0);

    /* Wait up to 2.5s for agent to deliver HELLO + METRICS */
    char resp[32768];
    bool agent_online = false;
    for (int i = 0; i < 20; i++) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 150000000L };
        (void)nanosleep(&ts, NULL);
        int st = http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U);
        assert(st == 200);
        if (strstr(resp, "\"online\":true") != NULL && strstr(resp, "\"ram_total_mb\"") != NULL) {
            agent_online = true;
            break;
        }
    }
    assert(agent_online);

    /* Strict Guest allowlist assertions */
    assert(strstr(resp, "\"is_admin\":false") != NULL);
    assert(strstr(resp, "\"pub-1\"") != NULL);
    assert(strstr(resp, "\"priv-1\"") == NULL);
    assert(strstr(resp, "\"TOP_SECRET_REMARK\"") == NULL);
    assert(strstr(resp, "\"VAULT_SECRET\"") == NULL);
    /* Billing is public like on any probe, this cycle's download and upload included; addresses are not */
    assert(strstr(resp, "\"price\":7.5") != NULL);
    assert(strstr(resp, "\"currency\":\"EUR\"") != NULL);
    assert(strstr(resp, "\"expires_at\":\"2027-01-15\"") != NULL);
    assert(strstr(resp, "\"ip4\"") == NULL);
    assert(strstr(resp, "\"ip6\"") == NULL);
    assert(strstr(resp, "127.0.0.1") == NULL);
    assert(strstr(resp, "\"cycle_rx_bytes\":") != NULL && strstr(resp, "\"cycle_tx_bytes\":") != NULL);
    assert(strstr(resp, "\"group\"") == NULL);
    /* Lifetime traffic is public; the back-office fields are not there at all */
    assert(strstr(resp, "\"total_rx_bytes\":") != NULL);
    assert(strstr(resp, "\"total_tx_bytes\":") != NULL);
    assert(strstr(resp, "\"agent_version\"") == NULL);
    assert(strstr(resp, "\"auto_renew\"") == NULL);
    assert(strstr(resp, "\"admin_username\"") == NULL);
    assert(strstr(resp, "\"mmdb_url\"") == NULL);
    assert(strstr(resp, "\"data_dir\"") == NULL);
    assert(strstr(resp, "\"mmdb_dl\"") == NULL);
    assert(strstr(resp, "mmdb") == NULL && strstr(resp, "\"geo_source\"") == NULL && strstr(resp, "\"geoip_mode\"") == NULL);
    assert(strstr(resp, "Soon Gone") == NULL && strstr(resp, "\"hidden\"") == NULL);
    assert(strstr(resp, "\"title\":\"culse\"") != NULL && strstr(resp, "INI") == NULL && strstr(resp, "ini-only") == NULL);
    /* Display order is public; the region is the last one the .mmdb resolved, kept while there is no database */
    assert(strstr(resp, "\"id\":\"pub-1\",\"name\":\"Public VIE\",\"priority\":0,\"region\":\"AT\"") != NULL);

    /* History: a guest gets every window an admin gets, at the same resolution, envelope included */
    static const char *const ranges[] = { "1h", "24h", "7d", "30d", "1y" };
    char hpath[96];
    for (size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
        (void)snprintf(hpath, sizeof(hpath), "/api/nodes/pub-1/history?range=%s", ranges[i]);
        assert(http_call(port, "GET", hpath, NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        (void)snprintf(hpath, sizeof(hpath), "\"range\":\"%s\",\"fine\":true", ranges[i]);
        assert(strstr(resp, hpath) != NULL);
        if (i < 2U) { /* the stored minute is in the 1m tier that serves 1h and 24h */
            assert(strstr(resp, "\"cpu\":42.0,") != NULL && strstr(resp, "\"cpu_min\":42.0,\"cpu_max\":42.0") != NULL);
            assert(strstr(resp, "\"rx_max\":5000") != NULL && strstr(resp, "\"mem_max\":") != NULL);
            assert(strstr(resp, "\"rtt_ms\":12.0,") != NULL && strstr(resp, "\"rtt_min\":12.0,\"rtt_max\":12.0") != NULL);
        }
    }
    /* No range means 24h; a range that does not exist is a bad request, not a permission problem */
    assert(http_call(port, "GET", "/api/nodes/pub-1/history", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"range\":\"24h\"") != NULL);
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=5y", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"bad_range\"}") == 0);
    /* A hidden node answers a guest exactly like one that does not exist */
    assert(http_call(port, "GET", "/api/nodes/priv-1/history?range=24h", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(strcmp(resp, "{\"error\":\"not_found\"}") == 0);
    assert(http_call(port, "GET", "/api/nodes/nope-1/history?range=24h", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(strcmp(resp, "{\"error\":\"not_found\"}") == 0);

    /* Admin endpoint requires auth */
    assert(http_call(port, "POST", "/api/admin/nodes", NULL, "{\"id\":\"x\"}", resp, sizeof(resp), NULL, 0U) == 401);

    /* Login needs the right username and the right password; every miss reads the same */
    char sid[128];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"root\",\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 401);
    assert(strcmp(resp, "{\"error\":\"invalid_credentials\"}") == 0 && sid[0] == '\0');
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"nope\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 401);
    assert(strcmp(resp, "{\"error\":\"invalid_credentials\"}") == 0 && sid[0] == '\0');
    assert(http_call(port, "POST", "/api/login", NULL, "{\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 401);
    assert(strcmp(resp, "{\"error\":\"invalid_credentials\"}") == 0 && sid[0] == '\0');
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(strlen(sid) == CULSE_SID_HEX_LEN);

    /* Admin sees hidden nodes + sensitive fields */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"is_admin\":true") != NULL);
    assert(strstr(resp, "\"priv-1\"") != NULL);
    assert(strstr(resp, "\"TOP_SECRET_REMARK\"") != NULL);
    assert(strstr(resp, "\"ip4\":\"") != NULL);
    assert(strstr(resp, "\"ip6\":\"") != NULL);
    /* A loopback peer is never presented as the node's address */
    assert(strstr(resp, "\"ip4\":\"127.0.0.1\"") == NULL);
    /* Back-office fields: agent version from HELLO, renew flag, login name, GeoIP download state */
    assert(strstr(resp, "\"agent_version\":\"" CULSE_VERSION "\"") != NULL);
    assert(strstr(resp, "\"agent_version\":\"\"") != NULL); /* priv-1 never said HELLO */
    assert(strstr(resp, "\"auto_renew\":false") != NULL);
    assert(strstr(resp, "\"admin_username\":\"admin\"") != NULL);
    assert(strstr(resp, "\"mmdb_url\":\"\"") != NULL);
    assert(strstr(resp, "\"data_dir\":\"/tmp\"") != NULL);
    /* GeoIP has one fixed file and no mode; where a region came from is not a field any more */
    assert(strstr(resp, "\"mmdb_path\":\"/tmp/geoip.mmdb\"") != NULL);
    assert(strstr(resp, "\"geoip_mode\"") == NULL && strstr(resp, "\"geo_source\"") == NULL);
    assert(strstr(resp, "\"id\":\"priv-1\",\"name\":\"Hidden Vault\",\"priority\":0,\"region\":\"US\"") != NULL);

    /* Deleting a node removes its row at once */
    assert(http_call(port, "DELETE", "/api/admin/nodes/gone-1", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 401);
    assert(http_call(port, "DELETE", "/api/admin/nodes/gone-1", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "DELETE", "/api/admin/nodes/gone-1", sid, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    {
        culse_config_t disk;
        load_db_config(db_path, &disk);
        assert(disk.node_count == 2U && cfg_node(&disk, "gone-1") == NULL);
    }
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"idle\",\"received\":0,\"total\":0,\"error\":\"\"}") != NULL);
    assert(strstr(resp, "\"total_rx_bytes\":") != NULL && strstr(resp, "\"total_tx_bytes\":") != NULL);

    /* Traffic correction: admin only, exact on a node with no agent attached */
    assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", NULL,
                     "{\"rx_bytes\":1073741824,\"tx_bytes\":2147483648}", resp, sizeof(resp), NULL, 0U) == 401);
    assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", sid,
                     "{\"rx_bytes\":1073741824,\"tx_bytes\":2147483648}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes/nope/traffic", sid,
                     "{\"rx_bytes\":1,\"tx_bytes\":1}", resp, sizeof(resp), NULL, 0U) == 404);
    assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", sid,
                     "{\"rx_bytes\":-5}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"cycle_rx_bytes\":1073741824") != NULL);
    assert(strstr(resp, "\"cycle_tx_bytes\":2147483648") != NULL);
    assert(strstr(resp, "\"cycle_used_bytes\":3221225472") != NULL);

    /* Lifetime totals: corrected on their own, without touching the cycle pair */
    assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", sid,
                     "{\"total_rx_bytes\":5000000000,\"total_tx_bytes\":7000000000}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"total_rx_bytes\":5000000000") != NULL);
    assert(strstr(resp, "\"total_tx_bytes\":7000000000") != NULL);
    assert(strstr(resp, "\"cycle_rx_bytes\":1073741824") != NULL);
    assert(strstr(resp, "\"cycle_tx_bytes\":2147483648") != NULL);
    /* Both pairs in one request */
    assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", sid,
                     "{\"rx_bytes\":10,\"tx_bytes\":20,\"total_rx_bytes\":3000,\"total_tx_bytes\":4000}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"cycle_rx_bytes\":10,\"cycle_tx_bytes\":20") != NULL);
    assert(strstr(resp, "\"total_rx_bytes\":3000,\"total_tx_bytes\":4000") != NULL);
    /* No pair, half a pair, or a non-integer: 400 and nothing moves */
    static const char *const bad_traffic[] = {
        "{}",
        "not json",
        "{\"total_rx_bytes\":1}",
        "{\"total_tx_bytes\":1}",
        "{\"rx_bytes\":1}",
        "{\"rx_bytes\":1,\"tx_bytes\":1,\"total_rx_bytes\":1}",
        "{\"total_rx_bytes\":1,\"total_tx_bytes\":1,\"tx_bytes\":1}",
        "{\"total_rx_bytes\":\"1\",\"total_tx_bytes\":1}",
        "{\"total_rx_bytes\":-1,\"total_tx_bytes\":1}",
        "{\"total_rx_bytes\":1.5,\"total_tx_bytes\":1}",
        "{\"rx_bytes\":null,\"tx_bytes\":1}"
    };
    for (size_t i = 0; i < sizeof(bad_traffic) / sizeof(bad_traffic[0]); i++) {
        assert(http_call(port, "POST", "/api/admin/nodes/priv-1/traffic", sid, bad_traffic[i],
                         resp, sizeof(resp), NULL, 0U) == 400);
        assert(strcmp(resp, "{\"error\":\"invalid_traffic\"}") == 0);
    }
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"cycle_rx_bytes\":10,\"cycle_tx_bytes\":20") != NULL);
    assert(strstr(resp, "\"total_rx_bytes\":3000,\"total_tx_bytes\":4000") != NULL);

    /* The admin's history is the same document; only hidden nodes are extra */
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"fine\":true") != NULL && strstr(resp, "\"cpu_max\":42.0") != NULL);
    /* The window carries the hub's clock, so a page lays the latency strip on the hub's time grid */
    {
        const char *nw = strstr(resp, "\"range\":\"1h\",\"fine\":true,\"now\":");
        assert(nw != NULL);
        long long hub_now = strtoll(nw + strlen("\"range\":\"1h\",\"fine\":true,\"now\":"), NULL, 10);
        long long wall = (long long)time(NULL);
        assert(hub_now > wall - 60 && hub_now < wall + 60);
    }
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1y", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/priv-1/history?range=24h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=5y", sid, NULL, resp, sizeof(resp), NULL, 0U) == 400);

    /* Admin creates a new node -> receives one-time bearer token */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"region\":\"JP\",\"priority\":50,\"billing_mode\":\"outbound\","
                     "\"traffic_quota_gb\":2000,\"price\":1200,\"currency\":\"JPY\",\"bill_cycle\":\"year\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"token\":\"culse_tk_") != NULL);
    char jp_tok[128];
    take_token(resp, jp_tok, sizeof(jp_tok));
    /* A region cannot be typed in: only the local .mmdb assigns one, and this hub has none */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":50,\"region\":\"\",\"region_name\":\"\"") != NULL);
    assert(strstr(resp, "\"JP\"") == NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"pub-1\",\"name\":\"Public VIE 2\",\"region\":\"CN\",\"priority\":7}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"pub-1\",\"name\":\"Public VIE 2\",\"priority\":7,\"region\":\"AT\"") != NULL);

    /* Priority: an integer, clamped to -9999..9999; anything else is refused and changes nothing */
    static const char *const bad_priority[] = {
        "{\"id\":\"jp-1\",\"name\":\"NOPE\",\"priority\":\"5\"}",
        "{\"id\":\"jp-1\",\"name\":\"NOPE\",\"priority\":1.5}",
        "{\"id\":\"jp-1\",\"name\":\"NOPE\",\"priority\":true}",
        "{\"id\":\"jp-1\",\"name\":\"NOPE\",\"priority\":null}",
        "{\"id\":\"brand-new\",\"name\":\"NOPE\",\"priority\":[1]}"
    };
    for (size_t i = 0; i < sizeof(bad_priority) / sizeof(bad_priority[0]); i++) {
        assert(http_call(port, "POST", "/api/admin/nodes", sid, bad_priority[i], resp, sizeof(resp), NULL, 0U) == 400);
        assert(strcmp(resp, "{\"error\":\"invalid_priority\"}") == 0);
    }
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "NOPE") == NULL && strstr(resp, "brand-new") == NULL);
    assert(strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":50,") != NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":123456}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":9999,") != NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":18446744073709551615}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":-50000}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":-9999,") != NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"priority\":-3}",
                     resp, sizeof(resp), NULL, 0U) == 200);

    /* Editing an existing node keeps its token and applies the new billing fields */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"jp-1\",\"name\":\"Tokyo IIJ\",\"bill_cycle\":\"quarter\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"token\"") == NULL);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo IIJ\",\"priority\":-3,") != NULL); /* left out, so kept */
    assert(strstr(resp, "\"price\":1200") != NULL);
    assert(strstr(resp, "\"currency\":\"JPY\"") != NULL);
    assert(strstr(resp, "\"bill_cycle\":\"quarter\"") != NULL);

    /*
     * A deleted node leaves nothing behind in the running hub either: added again under the same
     * id it gets a new token and counts from zero, and its old token stays dead.
     */
    char del_tok_old[128], del_tok_new[128];
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"del-1\",\"name\":\"Short Lived\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, del_tok_old, sizeof(del_tok_old));
    assert(http_call(port, "POST", "/api/admin/nodes/del-1/traffic", sid,
                     "{\"rx_bytes\":111,\"tx_bytes\":222,\"total_rx_bytes\":77777,\"total_tx_bytes\":88888}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"total_rx_bytes\":77777") != NULL);
    assert(http_call(port, "DELETE", "/api/admin/nodes/del-1", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "del-1") == NULL && strstr(resp, "bytes\":77777") == NULL);
    assert(http_call(port, "GET", "/api/nodes/del-1/history?range=1h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"del-1\",\"name\":\"Second Life\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, del_tok_new, sizeof(del_tok_new));
    assert(strcmp(del_tok_old, del_tok_new) != 0);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"name\":\"Second Life\"") != NULL);
    assert(strstr(resp, "bytes\":77777") == NULL && strstr(resp, "bytes\":88888") == NULL);
    assert(http_call(port, "POST", "/api/admin/nodes/del-1/traffic", sid,
                     "{\"total_rx_bytes\":55555,\"total_tx_bytes\":66666}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "DELETE", "/api/admin/nodes/del-1", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "del-1") == NULL);

    /* A node created through the API renews by default; the flag is editable and persisted */
    assert(strstr(resp, "\"auto_renew\":true") != NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"jp-1\",\"name\":\"Tokyo IIJ\",\"auto_renew\":false}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"auto_renew\":true") == NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"jp-1\",\"name\":\"Tokyo IIJ\",\"auto_renew\":true}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    {
        culse_config_t disk;
        load_db_config(db_path, &disk);
        assert(disk.node_count == 3 && strcmp(disk.nodes[2].id, "jp-1") == 0);
        assert(disk.nodes[2].auto_renew == true && disk.nodes[0].auto_renew == false);
        assert(disk.nodes[2].priority == -3 && disk.nodes[2].region[0] == '\0');
        assert(disk.nodes[2].bill_cycle == CULSE_CYCLE_QUARTER && strcmp(disk.nodes[2].currency, "JPY") == 0);
        assert(disk.nodes[0].priority == 7 && strcmp(disk.nodes[0].region, "AT") == 0);
        assert(strcmp(disk.nodes[0].name, "Public VIE 2") == 0 && strcmp(disk.nodes[0].private_remark, "TOP_SECRET_REMARK") == 0);
    }

    /*
     * The add form sends "create": an id that is taken is refused and the node keeps every field,
     * and an id left out is generated (six lowercase letters and digits, a letter first).
     */
    {
        assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"create\":true,\"id\":\"jp-1\",\"name\":\"NOPE\",\"priority\":1}",
                         resp, sizeof(resp), NULL, 0U) == 409);
        assert(strcmp(resp, "{\"error\":\"id_taken\"}") == 0);
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        assert(strstr(resp, "NOPE") == NULL && strstr(resp, "\"id\":\"jp-1\",\"name\":\"Tokyo IIJ\",\"priority\":-3,") != NULL);

        char gen[2][16];
        static const char *const bodies[2] = {
            "{\"create\":true,\"id\":\"\",\"name\":\"Auto One\"}",
            "{\"create\":true}"
        };
        for (size_t k = 0; k < 2U; k++) {
            assert(http_call(port, "POST", "/api/admin/nodes", sid, bodies[k], resp, sizeof(resp), NULL, 0U) == 200);
            char tok[128];
            take_token(resp, tok, sizeof(tok));
            const char *p = strstr(resp, "\"id\":\"");
            assert(p != NULL);
            p += 6;
            const char *end = strchr(p, '"');
            assert(end != NULL && end - p == 6);
            memcpy(gen[k], p, 6U);
            gen[k][6] = '\0';
            assert(gen[k][0] >= 'a' && gen[k][0] <= 'z');
            for (size_t i = 1; i < 6U; i++) {
                assert((gen[k][i] >= 'a' && gen[k][i] <= 'z') || (gen[k][i] >= '0' && gen[k][i] <= '9'));
            }
        }
        assert(strcmp(gen[0], gen[1]) != 0);
        /* Without a name either, the generated id names the node */
        char want[64];
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        (void)snprintf(want, sizeof(want), "\"id\":\"%s\",\"name\":\"Auto One\"", gen[0]);
        assert(strstr(resp, want) != NULL);
        (void)snprintf(want, sizeof(want), "\"id\":\"%s\",\"name\":\"%s\"", gen[1], gen[1]);
        assert(strstr(resp, want) != NULL);
        /* Without "create" the same request is still an upsert, as the editor and scripts use it */
        assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"\",\"name\":\"NOPE\"}",
                         resp, sizeof(resp), NULL, 0U) == 400);
        for (size_t k = 0; k < 2U; k++) {
            char path[64];
            (void)snprintf(path, sizeof(path), "/api/admin/nodes/%s", gen[k]);
            assert(http_call(port, "DELETE", path, sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        }
    }

    /* Changing the admin username in settings: validated, then the old name stops working */
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"admin_username\":\"bad name\",\"site_title\":\"NOPE\"}",
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"invalid_username\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"admin_username\":7}",
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"admin_username\":\"\"}",
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"admin_username\":\"admin\"") != NULL && strstr(resp, "NOPE") == NULL);
    /* C4: a credential change needs the current password; without it or with a wrong one nothing is saved */
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"admin_username\":\"ops-1\",\"site_title\":\"NOPE\"}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    assert(strcmp(resp, "{\"error\":\"invalid_current_password\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"admin_username\":\"ops-1\",\"current_password\":\"wrong\",\"site_title\":\"NOPE\"}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"new_password\":\"hijacked-pass\",\"current_password\":\"\"}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"new_password\":\"hijacked-pass\",\"current_password\":7}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"admin_username\":\"admin\"") != NULL && strstr(resp, "NOPE") == NULL);
    /* The unchanged name and an empty new password are not credential changes */
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"admin_username\":\"admin\",\"new_password\":\"\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"admin_username\":\"ops-1\",\"current_password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    /* The session that made the change stays valid */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"is_admin\":true") != NULL && strstr(resp, "\"admin_username\":\"ops-1\"") != NULL);
    char sid2[128];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid2, sizeof(sid2)) == 401);
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"ops-1\",\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid2, sizeof(sid2)) == 200);
    assert(strlen(sid2) == CULSE_SID_HEX_LEN);
    /* Guests still learn nothing about it */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "ops-1") == NULL && strstr(resp, "\"admin_username\"") == NULL);
    assert(strstr(resp, "\"auto_renew\"") == NULL && strstr(resp, "\"agent_version\"") == NULL);
    assert(strstr(resp, "\"total_rx_bytes\":") != NULL);

    /* Live TCPing add -> delete one -> delete all must immediately prune stale target results */
    {
        char pbody[512];
        (void)snprintf(pbody, sizeof(pbody),
                       "{\"targets\":["
                       "{\"id\":1,\"name\":\"p1\",\"host\":\"127.0.0.1\",\"port\":%u,\"interval_sec\":5,\"enabled\":true},"
                       "{\"id\":2,\"name\":\"p2\",\"host\":\"127.0.0.1\",\"port\":%u,\"interval_sec\":5,\"enabled\":true}]}",
                       (unsigned)port, (unsigned)port);
        assert(http_call(port, "POST", "/api/admin/pings", sid2, pbody, resp, sizeof(resp), NULL, 0U) == 200);
        bool got_both = false;
        for (int i = 0; i < 60; i++) {
            assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
            if (strstr(resp, "\"target_id\":1") != NULL && strstr(resp, "\"target_id\":2") != NULL) {
                got_both = true;
                break;
            }
            sleep_ms(100);
        }
        assert(got_both);
        /* Remove target #1, keeping only #2 */
        (void)snprintf(pbody, sizeof(pbody),
                       "{\"targets\":[{\"id\":2,\"name\":\"p2\",\"host\":\"127.0.0.1\",\"port\":%u,\"interval_sec\":5,\"enabled\":true}]}",
                       (unsigned)port);
        assert(http_call(port, "POST", "/api/admin/pings", sid2, pbody, resp, sizeof(resp), NULL, 0U) == 200);
        assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        assert(strstr(resp, "\"target_id\":1") == NULL && strstr(resp, "\"target_id\":2") != NULL);
        /* Remove all targets: live pings must clear immediately (no stale #2) */
        assert(http_call(port, "POST", "/api/admin/pings", sid2, "{\"targets\":[]}", resp, sizeof(resp), NULL, 0U) == 200);
        assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        assert(strstr(resp, "\"target_id\":1") == NULL && strstr(resp, "\"target_id\":2") == NULL);
        assert(strstr(resp, "\"pings\":[]") != NULL);
    }

    /* Settings and TCPing targets are in the database by the time the request is answered */
    assert(http_call(port, "POST", "/api/admin/settings", sid2,
                     "{\"site_title\":\"E2E Board\",\"theme\":\"dark\",\"globe_open\":false,\"offline_grace_sec\":120,"
                     "\"traffic_warn_pct\":80,\"expiry_warn_days\":10,\"telegram_chat_id\":\"-42\","
                     "\"webhook_url\":\"https://hooks.example/x\",\"geoip_mode\":\"manual\",\"mmdb_path\":\"/etc/passwd\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/pings", sid2,
                     "{\"targets\":["
                     "{\"name\":\"new\",\"host\":\"192.0.2.1\",\"port\":443,\"enabled\":false},"
                     "{\"id\":1,\"name\":\"one\",\"host\":\"192.0.2.2\",\"port\":80,\"enabled\":false},"
                     "{\"id\":1,\"name\":\"dup\",\"host\":\"192.0.2.3\",\"port\":80,\"enabled\":false},"
                     "{\"id\":9,\"host\":\"192.0.2.4\",\"port\":22,\"interval_sec\":60,\"enabled\":false}]}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid2, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"title\":\"E2E Board\",\"theme\":\"dark\",\"globe_open\":false") != NULL);
    /* The two retired GeoIP settings are ignored, not stored and not echoed */
    assert(strstr(resp, "\"mmdb_path\":\"/tmp/geoip.mmdb\"") != NULL && strstr(resp, "passwd") == NULL);
    assert(strstr(resp, "\"geoip_mode\"") == NULL && strstr(resp, "\"mmdb_active\":false") != NULL);
    /* A target without an id takes the lowest free one; an id named twice keeps its first use */
    assert(strstr(resp, "\"ping_targets\":[{\"id\":2,\"name\":\"new\",") != NULL);
    assert(strstr(resp, "{\"id\":1,\"name\":\"one\",") != NULL && strstr(resp, "\"dup\"") == NULL);
    assert(strstr(resp, "{\"id\":9,\"name\":\"192.0.2.4\",\"host\":\"192.0.2.4\",\"port\":22,\"interval_sec\":60,\"enabled\":false}") != NULL);
    {
        culse_config_t disk;
        load_db_config(db_path, &disk);
        assert(strcmp(disk.site_title, "E2E Board") == 0 && disk.theme == CULSE_THEME_DARK && !disk.globe_default_open);
        assert(disk.offline_grace_sec == 120U && disk.traffic_warn_pct == 80U && disk.expiry_warn_days == 10U);
        assert(strcmp(disk.telegram_chat_id, "-42") == 0 && strcmp(disk.webhook_url, "https://hooks.example/x") == 0);
        assert(disk.ping_count == 3U && disk.pings[0].id == 2U && disk.pings[1].id == 1U && disk.pings[2].id == 9U);
        assert(strcmp(disk.pings[0].name, "new") == 0 && !disk.pings[0].enabled && disk.pings[2].interval_sec == 60U);
    }
    /* A target that replaces a removed one in the same save does not take over its id or history */
    assert(http_call(port, "POST", "/api/admin/pings", sid2,
                     "{\"targets\":["
                     "{\"name\":\"swap\",\"host\":\"192.0.2.9\",\"port\":443,\"enabled\":false},"
                     "{\"id\":1,\"name\":\"one\",\"host\":\"192.0.2.2\",\"port\":80,\"enabled\":false},"
                     "{\"id\":9,\"host\":\"192.0.2.4\",\"port\":22,\"interval_sec\":60,\"enabled\":false}]}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid2, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"ping_targets\":[{\"id\":3,\"name\":\"swap\",") != NULL && strstr(resp, "\"name\":\"new\"") == NULL);
    assert(http_call(port, "POST", "/api/admin/pings", sid2,
                     "{\"targets\":["
                     "{\"id\":2,\"name\":\"new\",\"host\":\"192.0.2.1\",\"port\":443,\"enabled\":false},"
                     "{\"id\":1,\"name\":\"one\",\"host\":\"192.0.2.2\",\"port\":80,\"enabled\":false},"
                     "{\"id\":9,\"host\":\"192.0.2.4\",\"port\":22,\"interval_sec\":60,\"enabled\":false}]}",
                     resp, sizeof(resp), NULL, 0U) == 200);

    actx.stop = 1;
    (void)pthread_join(ath, NULL);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    {
        char who[32];
        assert(culse_auth_verify_node_token(culse_hub_auth(hub), jp_tok, who, sizeof(who)) && strcmp(who, "jp-1") == 0);
        assert(!culse_auth_verify_node_token(culse_hub_auth(hub), del_tok_old, who, sizeof(who)));
        assert(!culse_auth_verify_node_token(culse_hub_auth(hub), del_tok_new, who, sizeof(who)));
    }
    culse_hub_destroy(hub);

    /* Node tokens are rows of the nodes table; the secrets file holds none */
    {
        static char sec_text[8192];
        (void)slurp(sec_path, sec_text, sizeof(sec_text));
        assert(strstr(sec_text, "admin_password_hash = ") != NULL && strstr(sec_text, "node_token.") == NULL);
    }

    /* The hub never wrote to culse.ini */
    assert(slurp(ini_path, ini_after, sizeof(ini_after)) == ini_len && memcmp(ini_before, ini_after, ini_len) == 0);

    /* A restart loads exactly what the back office left in the database */
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    {
        const culse_config_t *rc = culse_hub_config(hub);
        assert(rc->node_count == 3U && cfg_node(rc, "gone-1") == NULL && cfg_node(rc, "ini-only") == NULL);
        assert(strcmp(rc->nodes[0].id, "pub-1") == 0 && strcmp(rc->nodes[1].id, "priv-1") == 0);
        assert(strcmp(rc->nodes[2].id, "jp-1") == 0);
        assert(strcmp(rc->nodes[0].name, "Public VIE 2") == 0 && rc->nodes[0].priority == 7);
        assert(strcmp(rc->nodes[0].region, "AT") == 0 && strcmp(rc->nodes[1].region, "US") == 0);
        assert(strcmp(rc->nodes[2].name, "Tokyo IIJ") == 0 && rc->nodes[2].priority == -3 && rc->nodes[2].auto_renew);
        assert(strcmp(rc->site_title, "E2E Board") == 0 && rc->traffic_warn_pct == 80U && rc->theme == CULSE_THEME_DARK);
        assert(rc->ping_count == 3U && rc->pings[0].id == 2U);
        /* The install-time keys still come from the file */
        assert(strcmp(rc->sqlite_path, db_path) == 0 && rc->listen_port == 28080U);
        char *guest = culse_proj_state_json(hub, false);
        assert(guest != NULL && strstr(guest, "\"title\":\"E2E Board\"") != NULL);
        assert(strstr(guest, "\"id\":\"pub-1\",\"name\":\"Public VIE 2\",\"priority\":7,\"region\":\"AT\"") != NULL);
        assert(strstr(guest, "priv-1") == NULL && strstr(guest, "192.0.2.") == NULL);
        free(guest);
        /* An agent keeps the token its node was created with; a deleted node's token stays dead */
        char who[32];
        assert(culse_auth_verify_node_token(culse_hub_auth(hub), jp_tok, who, sizeof(who)) && strcmp(who, "jp-1") == 0);
        assert(!culse_auth_verify_node_token(culse_hub_auth(hub), del_tok_new, who, sizeof(who)));
    }
    culse_hub_destroy(hub);
    assert(slurp(ini_path, ini_after, sizeof(ini_after)) == ini_len && memcmp(ini_before, ini_after, ini_len) == 0);

    /* The corrected lifetime totals were flushed with the ledger on shutdown */
    culse_storage_t *db = NULL;
    culse_traffic_ledger_t led;
    assert(culse_storage_open(db_path, &db) == CULSE_OK);
    assert(culse_storage_load_ledger(db, "priv-1", &led) == true);
    assert(led.rx_bytes == 10ULL && led.tx_bytes == 20ULL && led.total_rx == 3000ULL && led.total_tx == 4000ULL);
    /* ...and a deleted node's counters were not written back by that flush */
    assert(!culse_storage_load_ledger(db, "del-1", &led) && !culse_storage_load_ledger(db, "gone-1", &led));
    culse_storage_close(db);

    char wal[140], shm[140];
    (void)snprintf(wal, sizeof(wal), "%s-wal", db_path);
    (void)snprintf(shm, sizeof(shm), "%s-shm", db_path);
    (void)unlink(ini_path); (void)unlink(sec_path); (void)unlink(db_path);
    (void)unlink(wal); (void)unlink(shm);
}

static void renew_node(culse_config_t *cfg, const char *id, culse_bill_cycle_t cycle,
                       const char *expires_at, bool auto_renew) {
    culse_node_cfg_t *n = &cfg->nodes[cfg->node_count++];
    memset(n, 0, sizeof(*n));
    strcpy(n->id, id);
    strcpy(n->name, id);
    strcpy(n->currency, "USD");
    n->reset_day = 1U;
    n->bill_cycle = cycle;
    strcpy(n->expires_at, expires_at);
    n->auto_renew = auto_renew;
}

static const char *node_expiry(culse_config_t *cfg, const char *id) {
    for (size_t i = 0; i < cfg->node_count; i++) {
        if (strcmp(cfg->nodes[i].id, id) == 0) return cfg->nodes[i].expires_at;
    }
    return "?";
}

/* The minute tick calls culse_hub_auto_renew(); here it is driven directly with a fixed date. */
static void test_auto_renew(void) {
    char ini_path[128], sec_path[128], db_path[128];
    long pid = (long)getpid();
    (void)snprintf(ini_path, sizeof(ini_path), "/tmp/culse_renew_%ld.ini", pid);
    (void)snprintf(sec_path, sizeof(sec_path), "/tmp/culse_renew_sec_%ld.ini", pid);
    (void)snprintf(db_path,  sizeof(db_path),  "/tmp/culse_renew_%ld.db", pid);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);

    culse_config_t cfg;
    culse_config_init_defaults(&cfg);
    strcpy(cfg.sqlite_path, db_path);
    strcpy(cfg.secrets_file, sec_path);
    cfg.node_count = 0;
    renew_node(&cfg, "on-1",    CULSE_CYCLE_MONTH,   "2026-01-31", true);  /* connected, lapsed */
    renew_node(&cfg, "off-1",   CULSE_CYCLE_MONTH,   "2026-01-31", true);  /* lapsed, agent gone */
    renew_node(&cfg, "never-1", CULSE_CYCLE_MONTH,   "2026-01-31", true);  /* lapsed, never seen */
    renew_node(&cfg, "once-1",  CULSE_CYCLE_ONCE,    "2026-01-31", true);  /* connected, one-off */
    renew_node(&cfg, "man-1",   CULSE_CYCLE_MONTH,   "2026-01-31", false); /* connected, renewal off */
    renew_node(&cfg, "fut-1",   CULSE_CYCLE_YEAR,    "2026-06-01", true);  /* connected, not due */
    renew_node(&cfg, "today-1", CULSE_CYCLE_QUARTER, "2026-03-15", true);  /* connected, expires today */
    renew_node(&cfg, "blank-1", CULSE_CYCLE_MONTH,   "",           true);  /* connected, no date */
    renew_node(&cfg, "year-1",  CULSE_CYCLE_YEAR,    "2024-02-29", true);  /* connected, two years behind */
    write_ini(ini_path, db_path, sec_path, NULL);
    seed_db_config(db_path, &cfg); /* the state an earlier run of the hub left in the database */

    assert(setenv("CULSE_ADMIN_PASSWORD", "renew-secret", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_config_t *live_cfg = culse_hub_config(hub);

    static const char *const connected[] = { "on-1", "once-1", "man-1", "fut-1", "today-1", "blank-1", "year-1" };
    for (size_t i = 0; i < sizeof(connected) / sizeof(connected[0]); i++) {
        culse_node_live_t *lv = culse_hub_find_live(hub, connected[i], true);
        assert(lv != NULL);
        lv->presence = CULSE_NODE_ONLINE;
    }
    culse_node_live_t *off = culse_hub_find_live(hub, "off-1", true);
    assert(off != NULL && !culse_node_is_online(off));

    assert(culse_hub_auto_renew(hub, "2026-03-15") == 2U);
    assert(strcmp(node_expiry(live_cfg, "on-1"), "2026-03-31") == 0);   /* Jan 31 + 2 months, not Feb 28 + 1 */
    assert(strcmp(node_expiry(live_cfg, "year-1"), "2027-02-28") == 0);
    assert(strcmp(node_expiry(live_cfg, "off-1"), "2026-01-31") == 0);
    assert(strcmp(node_expiry(live_cfg, "never-1"), "2026-01-31") == 0);
    assert(strcmp(node_expiry(live_cfg, "once-1"), "2026-01-31") == 0);
    assert(strcmp(node_expiry(live_cfg, "man-1"), "2026-01-31") == 0);
    assert(strcmp(node_expiry(live_cfg, "fut-1"), "2026-06-01") == 0);
    assert(strcmp(node_expiry(live_cfg, "today-1"), "2026-03-15") == 0);
    assert(strcmp(node_expiry(live_cfg, "blank-1"), "") == 0);

    /* Persisted in the database at once, flags included */
    culse_config_t disk;
    load_db_config(db_path, &disk);
    assert(disk.node_count == 9U);
    assert(strcmp(node_expiry(&disk, "on-1"), "2026-03-31") == 0);
    assert(strcmp(node_expiry(&disk, "year-1"), "2027-02-28") == 0);
    assert(strcmp(node_expiry(&disk, "off-1"), "2026-01-31") == 0);
    assert(disk.nodes[0].auto_renew == true && disk.nodes[4].auto_renew == false);

    /* Nothing is due any more, so nothing is rewritten */
    assert(culse_hub_auto_renew(hub, "2026-03-15") == 0U);
    assert(culse_hub_auto_renew(hub, "not-a-date") == 0U);

    /* The day after: on-1 and today-1 move on; the agent of off-1 comes back and it catches up */
    off->presence = CULSE_NODE_ONLINE;
    assert(culse_hub_auto_renew(hub, "2026-04-01") == 3U);
    assert(strcmp(node_expiry(live_cfg, "on-1"), "2026-04-30") == 0);
    assert(strcmp(node_expiry(live_cfg, "today-1"), "2026-06-15") == 0);
    assert(strcmp(node_expiry(live_cfg, "off-1"), "2026-04-30") == 0);
    assert(strcmp(node_expiry(live_cfg, "never-1"), "2026-01-31") == 0);
    assert(strcmp(node_expiry(live_cfg, "man-1"), "2026-01-31") == 0);

    culse_hub_destroy(hub);

    /* A restart starts from the renewed dates */
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    live_cfg = culse_hub_config(hub);
    assert(live_cfg->node_count == 9U);
    assert(strcmp(node_expiry(live_cfg, "on-1"), "2026-04-30") == 0);
    assert(strcmp(node_expiry(live_cfg, "today-1"), "2026-06-15") == 0);
    assert(strcmp(node_expiry(live_cfg, "off-1"), "2026-04-30") == 0);
    assert(strcmp(node_expiry(live_cfg, "year-1"), "2027-02-28") == 0);
    assert(strcmp(node_expiry(live_cfg, "never-1"), "2026-01-31") == 0);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
}

/* ---- Tiny HTTP file server for the .mmdb download test ---- */

#define MMDB_MARKER "\xab\xcd\xef" "MaxMind.com"

/*
 * The smallest database libmaxminddb accepts: an IPv4 tree of one node whose two records both point
 * at the same data entry, so every address resolves to it.
 *   { country: { iso_code: "AT" }, location: { latitude: 48.25, longitude: 16.5 } }
 */
static const char REAL_MMDB[] =
    "\x00\x00\x11\x00\x00\x11"                                   /* node 0: left = right = data offset 0 */
    "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00" /* data section separator */
    "\xe2"
      "\x47" "country"   "\xe1" "\x48" "iso_code" "\x42" "AT"
      "\x48" "location"  "\xe2" "\x48" "latitude"  "\x68\x40\x48\x20\x00\x00\x00\x00\x00"
                                "\x49" "longitude" "\x68\x40\x30\x80\x00\x00\x00\x00\x00"
    MMDB_MARKER
    "\xe9"
      "\x5b" "binary_format_major_version" "\xa1\x02"
      "\x5b" "binary_format_minor_version" "\xa0"
      "\x4b" "build_epoch"                 "\x01\x02\x01"
      "\x4d" "database_type"               "\x44" "Test"
      "\x4b" "description"                 "\xe0"
      "\x4a" "ip_version"                  "\xa1\x04"
      "\x49" "languages"                   "\x00\x04"
      "\x4a" "node_count"                  "\xc1\x01"
      "\x4b" "record_size"                 "\xa1\x18";
#define REAL_MMDB_LEN (sizeof(REAL_MMDB) - 1U)

typedef struct {
    int                   lfd;
    uint16_t              port;
    volatile sig_atomic_t stop;
} file_srv_t;

static void srv_send(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void srv_send_str(int fd, const char *s) {
    srv_send(fd, s, strlen(s));
}

static void srv_handle(file_srv_t *srv, int fd) {
    char req[2048];
    size_t got = 0;
    while (got + 1U < sizeof(req)) {
        ssize_t n = recv(fd, req + got, sizeof(req) - 1U - got, 0);
        if (n <= 0) return;
        got += (size_t)n;
        req[got] = '\0';
        if (strstr(req, "\r\n\r\n") != NULL) break;
    }
    /* Every request must be a well-formed GET that names this server in Host */
    char host_line[64];
    (void)snprintf(host_line, sizeof(host_line), "\r\nHost: 127.0.0.1:%u\r\n", srv->port);
    if (strncmp(req, "GET /", 5U) != 0 || strstr(req, host_line) == NULL ||
        strstr(req, "\r\nUser-Agent: " CULSE_USER_AGENT "\r\n") == NULL) {
        srv_send_str(fd, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    char path[256];
    size_t pl = strcspn(req + 4, " ");
    if (pl >= sizeof(path)) pl = sizeof(path) - 1U;
    memcpy(path, req + 4, pl);
    path[pl] = '\0';

    char buf[512];
    if (strcmp(path, "/abs") == 0) {
        /* absolute redirect, then a relative one, then the file */
        (void)snprintf(buf, sizeof(buf),
                       "HTTP/1.1 301 Moved Permanently\r\nLocation: http://127.0.0.1:%u/dl/hop?x=1\r\n"
                       "Content-Length: 0\r\nConnection: close\r\n\r\n", srv->port);
        srv_send_str(fd, buf);
    } else if (strcmp(path, "/dl/hop?x=1") == 0) {
        srv_send_str(fd, "HTTP/1.1 302 Found\r\nlocation: good.mmdb?sig=abc\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (strcmp(path, "/dl/good.mmdb?sig=abc") == 0) {
        /* chunked, with a pause in the middle so a second request finds the first still running */
        char block[1024];
        memset(block, 'G', sizeof(block));
        srv_send_str(fd, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                         "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n4");
        srv_send_str(fd, "00;ext=1\r\n");
        srv_send(fd, block, sizeof(block));
        srv_send_str(fd, "\r\n");
        sleep_ms(900);
        srv_send_str(fd, "400\r\n");
        srv_send(fd, block, sizeof(block));
        srv_send_str(fd, "\r\n1E\r\n" MMDB_MARKER "0123456789abcdef\r\n0\r\nX-Trailer: 1\r\n\r\n");
    } else if (strcmp(path, "/len.mmdb") == 0) {
        static const char body[] = "LLLLLLLLLLLLLLLLLLLLLLLLLLLLLLLL" MMDB_MARKER "meta";
        (void)snprintf(buf, sizeof(buf), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                       sizeof(body) - 1U);
        srv_send_str(fd, buf);
        srv_send(fd, body, sizeof(body) - 1U);
    } else if (strcmp(path, "/real.mmdb") == 0) {
        (void)snprintf(buf, sizeof(buf), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                       REAL_MMDB_LEN);
        srv_send_str(fd, buf);
        srv_send(fd, REAL_MMDB, REAL_MMDB_LEN);
    } else if (strcmp(path, "/close.mmdb") == 0) {
        /* no length at all: the body ends when the connection does */
        srv_send_str(fd, "HTTP/1.0 200 OK\r\n\r\nCCCCCCCC" MMDB_MARKER "tail");
    } else if (strcmp(path, "/bad.bin") == 0) {
        char block[4096];
        memset(block, 'z', sizeof(block));
        srv_send_str(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4096\r\nConnection: close\r\n\r\n");
        srv_send(fd, block, sizeof(block));
    } else if (strcmp(path, "/short.mmdb") == 0) {
        srv_send_str(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5000\r\nConnection: close\r\n\r\n" MMDB_MARKER "cut");
    } else if (strcmp(path, "/huge.mmdb") == 0) {
        srv_send_str(fd, "HTTP/1.1 200 OK\r\nContent-Length: 536870913\r\nConnection: close\r\n\r\n");
    } else if (strcmp(path, "/loop") == 0) {
        srv_send_str(fd, "HTTP/1.1 302 Found\r\nLocation: /loop\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (strcmp(path, "/noloc") == 0) {
        srv_send_str(fd, "HTTP/1.1 302 Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (strcmp(path, "/ftp") == 0) {
        srv_send_str(fd, "HTTP/1.1 302 Found\r\nLocation: ftp://127.0.0.1/x.mmdb\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else {
        srv_send_str(fd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    }
}

static void *file_srv_thread_fn(void *arg) {
    file_srv_t *srv = (file_srv_t *)arg;
    while (srv->stop == 0) {
        struct pollfd pfd = { .fd = srv->lfd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 100) <= 0) continue;
        int fd = accept(srv->lfd, NULL, NULL);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        srv_handle(srv, fd);
        (void)shutdown(fd, SHUT_WR);
        close(fd);
    }
    return NULL;
}

static bool file_exists(const char *path, long long *out_size) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (out_size != NULL) *out_size = (long long)st.st_size;
    return true;
}

/* Starts a download and waits for the hub to report it finished; returns the HTTP status of the start. */
static int run_download(uint16_t port, const char *sid, uint16_t srv_port, const char *srv_path,
                        char *resp, size_t cap) {
    char body[256];
    (void)snprintf(body, sizeof(body), "{\"url\":\"http://127.0.0.1:%u%s\"}", srv_port, srv_path);
    int st = http_call(port, "POST", "/api/admin/geoip/download", sid, body, resp, cap, NULL, 0U);
    if (st != 202) return st;
    assert(strcmp(resp, "{\"ok\":true}") == 0);
    for (int i = 0; i < 150; i++) {
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, cap, NULL, 0U) == 200);
        if (strstr(resp, "\"mmdb_dl\":{\"state\":\"running\"") == NULL) return 202;
        sleep_ms(50);
    }
    assert(!"download never finished");
    return 0;
}

static void test_mmdb_download(void) {
    char dir[96], ini_path[128], sec_path[128], db_path[128], mmdb_path[128], part_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_dl_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    (void)snprintf(mmdb_path, sizeof(mmdb_path), "%s/geoip.mmdb", dir);
    (void)snprintf(part_path, sizeof(part_path), "%s.part", mmdb_path);
    (void)mkdir(dir, 0700);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    (void)unlink(mmdb_path);

    /* A .part file left by an interrupted run is cleared when the hub starts */
    FILE *stale = fopen(part_path, "w");
    assert(stale != NULL);
    fputs("stale", stale);
    assert(fclose(stale) == 0);

    /*
     * A first start on an empty data directory. The INI is stuffed with a title, alert settings, a
     * TCPing target and a node; the hub takes its four keys and starts with defaults, no targets
     * and no nodes, and writes nothing of the rest into the database either.
     */
    write_ini(ini_path, db_path, sec_path,
              "site_title = From The INI\n"
              "theme = dark\n"
              "globe_default_open = false\n"
              "\n[geoip]\nmode = mmdb\nmmdb_path = /tmp/culse_elsewhere.mmdb\nmmdb_url = http://ini.example/geo.mmdb\n"
              "\n[alerts]\noffline_grace_sec = 600\ntraffic_warn_pct = 50\nexpiry_warn_days = 30\n"
              "telegram_chat_id = -100999\nwebhook_url = https://hooks.example/from-ini\n"
              "\n[ping.1]\nname = INI Target\nhost = 192.0.2.9\nport = 443\ninterval_sec = 30\nenabled = true\n"
              "\n[node.x]\nname = INI Node\nregion = CN\nhidden = false\nprice = 9.99\nprivate_remark = from the ini\n");

    assert(setenv("CULSE_ADMIN_PASSWORD", "dl-admin-secret", 1) == 0);
    assert(setenv("CULSE_ADMIN_USER", "geo.admin", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    assert(unsetenv("CULSE_ADMIN_USER") == 0);
    assert(!file_exists(part_path, NULL));
    {
        const culse_config_t *fc = culse_hub_config(hub);
        assert(fc->node_count == 0U && fc->ping_count == 0U);
        assert(strcmp(fc->site_title, "culse") == 0 && fc->theme == CULSE_THEME_AUTO && fc->globe_default_open);
        assert(fc->offline_grace_sec == 90U && fc->traffic_warn_pct == 85U && fc->expiry_warn_days == 7U);
        assert(fc->telegram_chat_id[0] == '\0' && fc->webhook_url[0] == '\0' && fc->mmdb_url[0] == '\0');
        assert(strcmp(fc->sqlite_path, db_path) == 0 && strcmp(fc->secrets_file, sec_path) == 0);
        assert(!culse_geoip_is_mmdb_active(culse_hub_geoip(hub)));
        char *st = culse_proj_state_json(hub, true);
        assert(st != NULL && strstr(st, "\"ping_targets\":[]") != NULL && strstr(st, "\"nodes\":[]") != NULL);
        assert(strstr(st, "\"title\":\"culse\",\"theme\":\"auto\",\"globe_open\":true") != NULL);
        assert(strstr(st, "INI") == NULL && strstr(st, "ini") == NULL && strstr(st, "192.0.2.9") == NULL);
        free(st);
        culse_config_t disk;
        load_db_config(db_path, &disk);
        assert(disk.node_count == 0U && disk.ping_count == 0U && strcmp(disk.site_title, "culse") == 0);
        assert(disk.traffic_warn_pct == 85U && disk.webhook_url[0] == '\0' && disk.mmdb_url[0] == '\0');
    }
    assert(strcmp(culse_hub_auth(hub)->admin_user, "geo.admin") == 0);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "dl-admin-secret") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    file_srv_t srv = { .lfd = -1, .port = 0, .stop = 0 };
    srv.lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(srv.lfd >= 0);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(srv.lfd, (struct sockaddr *)&sin, sizeof(sin)) == 0 && listen(srv.lfd, 8) == 0);
    socklen_t slen = sizeof(sin);
    assert(getsockname(srv.lfd, (struct sockaddr *)&sin, &slen) == 0);
    srv.port = ntohs(sin.sin_port);
    pthread_t sth;
    assert(pthread_create(&sth, NULL, file_srv_thread_fn, &srv) == 0);

    char resp[32768], sid[128], body[1024], want[256];
    /* The username given through CULSE_ADMIN_USER at first start is the one that logs in */
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"dl-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 401);
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"geo.admin\",\"password\":\"dl-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* Admin only; rejects anything that is not a plain http(s) link */
    (void)snprintf(body, sizeof(body), "{\"url\":\"http://127.0.0.1:%u/len.mmdb\"}", srv.port);
    assert(http_call(port, "POST", "/api/admin/geoip/download", NULL, body, resp, sizeof(resp), NULL, 0U) == 401);
    assert(http_call(port, "POST", "/api/admin/geoip/download", sid, "{nope", resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"bad_json\"}") == 0);
    static const char *const bad_urls[] = {
        "{}",
        "{\"url\":7}",
        "{\"url\":\"\"}",
        "{\"url\":\"geoip.mmdb\"}",
        "{\"url\":\"/etc/passwd\"}",
        "{\"url\":\"file:///etc/passwd\"}",
        "{\"url\":\"ftp://example.org/GeoLite2-City.mmdb\"}",
        "{\"url\":\"ws://example.org/GeoLite2-City.mmdb\"}",
        "{\"url\":\"http://\"}",
        "{\"url\":\"http:///GeoLite2-City.mmdb\"}",
        "{\"url\":\"http://example.org:0/a.mmdb\"}",
        "{\"url\":\"http://example.org:99999/a.mmdb\"}",
        "{\"url\":\"http://user:pw@example.org/a.mmdb\"}",
        "{\"url\":\"http://example.org/a b.mmdb\"}",
        "{\"url\":\"http://example.org/a.mmdb\\r\\nX-Injected: 1\"}"
    };
    for (size_t i = 0; i < sizeof(bad_urls) / sizeof(bad_urls[0]); i++) {
        assert(http_call(port, "POST", "/api/admin/geoip/download", sid, bad_urls[i], resp, sizeof(resp), NULL, 0U) == 400);
        assert(strcmp(resp, "{\"error\":\"invalid_url\"}") == 0);
    }
    {
        /* longer than the setting that remembers the link */
        char longurl[CULSE_FETCH_URL_MAX + 64U];
        memset(longurl, 'a', sizeof(longurl));
        memcpy(longurl, "{\"url\":\"http://h/", 17U);
        memcpy(longurl + sizeof(longurl) - 3U, "\"}", 3U);
        assert(http_call(port, "POST", "/api/admin/geoip/download", sid, longurl, resp, sizeof(resp), NULL, 0U) == 400);
        assert(strcmp(resp, "{\"error\":\"invalid_url\"}") == 0);
    }
#if !CULSE_HAVE_MBEDTLS
    /* Without TLS in the build an https link is refused up front, and the answer says why */
    assert(http_call(port, "POST", "/api/admin/geoip/download", sid,
                     "{\"url\":\"https://example.org/GeoLite2-City.mmdb\"}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"https_unsupported\"}") == 0);
#endif
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"idle\",\"received\":0,\"total\":0,\"error\":\"\"}") != NULL);
    assert(strstr(resp, "\"geoip_mode\"") == NULL && strstr(resp, "\"mmdb_active\":false") != NULL);
    (void)snprintf(want, sizeof(want), "\"data_dir\":\"%s\"", dir);
    assert(strstr(resp, want) != NULL);
    /* The database has one place, known before anything was downloaded */
    (void)snprintf(want, sizeof(want), "\"mmdb_path\":\"%s\"", mmdb_path);
    assert(strstr(resp, want) != NULL);

    /* A node with an agent attached, so there is an address to resolve once a database arrives */
    char geo_tok[128] = "";
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"geo-1\",\"name\":\"Geo\",\"region\":\"US\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    {
        const char *tk = strstr(resp, "\"token\":\"");
        assert(tk != NULL);
        tk += 9;
        size_t tl = strcspn(tk, "\"");
        assert(tl > 9U && tl < sizeof(geo_tok));
        memcpy(geo_tok, tk, tl);
        geo_tok[tl] = '\0';
    }
    agent_run_ctx_t actx;
    memset(&actx, 0, sizeof(actx));
    (void)snprintf(actx.url, sizeof(actx.url), "ws://127.0.0.1:%u/ws/agent", port);
    strcpy(actx.token, geo_tok);
    pthread_t ath;
    assert(pthread_create(&ath, NULL, agent_thread_fn, &actx) == 0);
    bool geo_online = false;
    for (int i = 0; i < 40 && !geo_online; i++) {
        sleep_ms(100);
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        geo_online = strstr(resp, "\"online\":true") != NULL && strstr(resp, "\"agent_version\":\"" CULSE_VERSION "\"") != NULL;
    }
    assert(geo_online);
    /* No database, no region, whatever the request tried to set */
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":0,\"region\":\"\",\"region_name\":\"\"") != NULL);
    assert(!file_exists(mmdb_path, NULL) && !file_exists(part_path, NULL));

    /* A real download: absolute redirect -> relative redirect -> chunked body */
    (void)snprintf(body, sizeof(body), "{\"url\":\"http://127.0.0.1:%u/abs\"}", srv.port);
    assert(http_call(port, "POST", "/api/admin/geoip/download", sid, body, resp, sizeof(resp), NULL, 0U) == 202);
    assert(strcmp(resp, "{\"ok\":true}") == 0);
    /* The hub answered at once and keeps serving while the worker is still waiting on the body */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"running\"") != NULL);
    assert(http_call(port, "POST", "/api/admin/geoip/download", sid, body, resp, sizeof(resp), NULL, 0U) == 409);
    assert(strcmp(resp, "{\"error\":\"download_running\"}") == 0);
    for (int i = 0; i < 150; i++) {
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        if (strstr(resp, "\"mmdb_dl\":{\"state\":\"running\"") == NULL) break;
        sleep_ms(50);
    }
    const long long good_size = 1024LL + 1024LL + 30LL;
    (void)snprintf(want, sizeof(want), "\"mmdb_dl\":{\"state\":\"done\",\"received\":%lld,\"total\":%lld,\"error\":\"\"}",
                   good_size, good_size);
    assert(strstr(resp, want) != NULL);
    /* The hub remembers the link; these bytes only carry the marker, so nothing is loaded from them */
    assert(strstr(resp, "\"mmdb_active\":false") != NULL);
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":0,\"region\":\"\"") != NULL);
    (void)snprintf(want, sizeof(want), "\"mmdb_url\":\"http://127.0.0.1:%u/abs\"", srv.port);
    assert(strstr(resp, want) != NULL);
    long long sz = 0;
    assert(file_exists(mmdb_path, &sz) && sz == good_size);
    assert(!file_exists(part_path, NULL));
    {
        /* exactly the bytes that were served, chunk framing removed */
        char file[2200];
        FILE *fp = fopen(mmdb_path, "rb");
        assert(fp != NULL);
        assert(fread(file, 1U, sizeof(file), fp) == (size_t)good_size);
        assert(fclose(fp) == 0);
        for (size_t i = 0; i < 2048U; i++) assert(file[i] == 'G');
        assert(memcmp(file + 2048, MMDB_MARKER "0123456789abcdef", 30U) == 0);

        culse_config_t disk;
        load_db_config(db_path, &disk);
        (void)snprintf(want, sizeof(want), "http://127.0.0.1:%u/abs", srv.port);
        assert(strcmp(disk.mmdb_url, want) == 0);
    }
    /* Guests see none of it */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "mmdb") == NULL && strstr(resp, "\"data_dir\"") == NULL && strstr(resp, dir) == NULL);

    /* A body without the MaxMind marker is rejected: no .part left, the good database untouched */
    assert(run_download(port, sid, srv.port, "/bad.bin", resp, sizeof(resp)) == 202);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"error\",\"received\":4096,\"total\":4096,\"error\":\"not_mmdb\"}") != NULL);
    assert(!file_exists(part_path, NULL));
    assert(file_exists(mmdb_path, &sz) && sz == good_size);
    (void)snprintf(want, sizeof(want), "\"mmdb_url\":\"http://127.0.0.1:%u/abs\"", srv.port);
    assert(strstr(resp, want) != NULL);

    /* Other failures, each with its own code, each leaving the directory as it was */
    static const struct { const char *path; const char *code; } fails[] = {
        { "/missing.mmdb", "http_404" },
        { "/short.mmdb",   "truncated" },
        { "/huge.mmdb",    "too_large" },
        { "/loop",         "too_many_redirects" },
        { "/noloc",        "bad_redirect" },
        { "/ftp",          "bad_redirect" }
    };
    for (size_t i = 0; i < sizeof(fails) / sizeof(fails[0]); i++) {
        assert(run_download(port, sid, srv.port, fails[i].path, resp, sizeof(resp)) == 202);
        (void)snprintf(want, sizeof(want), "\"error\":\"%s\"}", fails[i].code);
        assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"error\"") != NULL);
        assert(strstr(resp, want) != NULL);
        assert(!file_exists(part_path, NULL));
        assert(file_exists(mmdb_path, &sz) && sz == good_size);
    }
    {
        /* nothing listening: the port of a socket that was bound and closed again */
        int tfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(tfd >= 0);
        struct sockaddr_in dead;
        memset(&dead, 0, sizeof(dead));
        dead.sin_family = AF_INET;
        dead.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t dl = sizeof(dead);
        assert(bind(tfd, (struct sockaddr *)&dead, sizeof(dead)) == 0);
        assert(getsockname(tfd, (struct sockaddr *)&dead, &dl) == 0);
        close(tfd);
        assert(run_download(port, sid, ntohs(dead.sin_port), "/x.mmdb", resp, sizeof(resp)) == 202);
        assert(strstr(resp, "\"error\":\"connect_failed\"}") != NULL);
        assert(file_exists(mmdb_path, &sz) && sz == good_size);
    }

    /* Content-Length and close-delimited bodies work too, and replace the previous database */
    assert(run_download(port, sid, srv.port, "/len.mmdb", resp, sizeof(resp)) == 202);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"done\",\"received\":50,\"total\":50,\"error\":\"\"}") != NULL);
    assert(file_exists(mmdb_path, &sz) && sz == 50LL);
    (void)snprintf(want, sizeof(want), "\"mmdb_url\":\"http://127.0.0.1:%u/len.mmdb\"", srv.port);
    assert(strstr(resp, want) != NULL);
    assert(run_download(port, sid, srv.port, "/close.mmdb", resp, sizeof(resp)) == 202);
    assert(strstr(resp, "\"mmdb_dl\":{\"state\":\"done\",\"received\":26,\"total\":26,\"error\":\"\"}") != NULL);
    assert(file_exists(mmdb_path, &sz) && sz == 26LL);
    assert(!file_exists(part_path, NULL));

    /* A database libmaxminddb can read: it is loaded on the spot and the connected node gets its region */
    assert(run_download(port, sid, srv.port, "/real.mmdb", resp, sizeof(resp)) == 202);
    (void)snprintf(want, sizeof(want), "\"mmdb_dl\":{\"state\":\"done\",\"received\":%zu,\"total\":%zu,\"error\":\"\"}",
                   REAL_MMDB_LEN, REAL_MMDB_LEN);
    assert(strstr(resp, want) != NULL);
    assert(file_exists(mmdb_path, &sz) && sz == (long long)REAL_MMDB_LEN);
#if CULSE_HAVE_MAXMINDDB
    assert(strstr(resp, "\"mmdb_active\":true") != NULL);
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":0,\"region\":\"AT\",") != NULL);
    assert(strstr(resp, "\"lat\":48.25,\"lon\":16.5") != NULL);
    /* Guests see the region, and still nothing about where it came from */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":0,\"region\":\"AT\",") != NULL);
    assert(strstr(resp, "mmdb") == NULL && strstr(resp, "\"geo_source\"") == NULL);
    /* Editing the node cannot move it somewhere else */
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"geo-1\",\"name\":\"Geo\",\"region\":\"US\",\"priority\":4}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":4,\"region\":\"AT\",") != NULL);
    {
        culse_config_t disk;
        load_db_config(db_path, &disk);
        assert(disk.node_count == 1U && strcmp(disk.nodes[0].region, "AT") == 0 && disk.nodes[0].priority == 4);
        assert(disk.nodes[0].has_coords && disk.nodes[0].lat == 48.25 && disk.nodes[0].lon == 16.5);
    }
#else
    assert(strstr(resp, "\"mmdb_active\":false") != NULL);
    assert(strstr(resp, "\"id\":\"geo-1\",\"name\":\"Geo\",\"priority\":0,\"region\":\"\"") != NULL);
#endif

    actx.stop = 1;
    (void)pthread_join(ath, NULL);
    srv.stop = 1;
    (void)pthread_join(sth, NULL);
    close(srv.lfd);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    sleep_ms(100); /* let the last detached worker drop its reference before the leak check */

    /* After a restart the file at the fixed path is loaded again and the offline node keeps its region */
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    assert(culse_hub_config(hub)->node_count == 1U);
#if CULSE_HAVE_MAXMINDDB
    assert(culse_geoip_is_mmdb_active(culse_hub_geoip(hub)));
    assert(strcmp(culse_hub_config(hub)->nodes[0].region, "AT") == 0);
    {
        char *guest = culse_proj_state_json(hub, false);
        assert(guest != NULL && strstr(guest, "\"priority\":4,\"region\":\"AT\",") != NULL);
        assert(strstr(guest, "\"online\":false") != NULL && strstr(guest, "\"lat\":48.25,\"lon\":16.5") != NULL);
        free(guest);
    }
#endif
    (void)snprintf(want, sizeof(want), "http://127.0.0.1:%u/real.mmdb", srv.port);
    assert(strcmp(culse_hub_config(hub)->mmdb_url, want) == 0);
    culse_hub_destroy(hub);

    (void)unlink(mmdb_path);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0); /* nothing else was ever written into the data directory */
}

/* Raw HTTP request helper allowing custom headers and binary response inspection */
static int http_call_raw(uint16_t port, const char *method, const char *path,
                         const char *extra_hdrs, const char *body,
                         uint8_t *out_buf, size_t out_cap, size_t *out_len) {
    culse_conn_t *c = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 5000U, &c) == CULSE_OK);

    size_t blen = body ? strlen(body) : 0U;
    char req[1536];
    int rn = snprintf(req, sizeof(req),
                      "%s %s HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%u\r\n"
                      "%s"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      method, path, port,
                      extra_hdrs ? extra_hdrs : "",
                      blen);
    assert(rn > 0 && (size_t)rn < sizeof(req));
    assert(culse_conn_write_all(c, (const uint8_t *)req, (size_t)rn) == CULSE_OK);
    if (blen > 0U) {
        assert(culse_conn_write_all(c, (const uint8_t *)body, blen) == CULSE_OK);
    }

    size_t got = 0;
    while (got < out_cap) {
        ssize_t n = culse_conn_read(c, out_buf + got, out_cap - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    culse_conn_close(c);
    if (out_len) *out_len = got;
    if (got < 12U) return 0;
    culse_http_resp_t resp;
    if (culse_http_parse_response((const char *)out_buf, got, &resp) != 0) return 0;
    return resp.status_code;
}

static void test_prod_hardening(void) {
    char dir[128], ini_path[160], db_path[160], sec_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_prod_%ld", (long)getpid());
    assert(mkdir(dir, 0700) == 0);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    write_ini(ini_path, db_path, sec_path, "");

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_auth_t *auth = culse_hub_auth(hub);
    auth->argon2_mem_kib = 1024U;
    auth->argon2_passes = 2U;
    assert(culse_auth_set_password(auth, "prod-secret-pass") == CULSE_OK);
#if CULSE_HAVE_SQLITE3
    /* Inflate metrics_1m before starting hub thread so the SQLite file exceeds 300 KiB */
    culse_metric_row_t *mrows = calloc(1000U, sizeof(*mrows));
    assert(mrows != NULL);
    for (size_t batch = 0; batch < 10U; batch++) {
        for (size_t i = 0; i < 1000U; i++) {
            (void)snprintf(mrows[i].node_id, sizeof(mrows[i].node_id), "bak-%02zu", i % 60U);
            mrows[i].ts = 1796400000LL + (int64_t)(batch * 1000U + i) * 60LL;
            mrows[i].cpu_permille = (uint16_t)(i % 1000U);
        }
        assert(culse_storage_flush_batch(culse_hub_storage(hub), mrows, 1000U, NULL, 0U, NULL, 0U) == CULSE_OK);
    }
    free(mrows);
#endif
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    /*
     * 1. Behind a loopback proxy the login rate limit is keyed by the LAST X-Forwarded-For entry,
     *    the one the proxy appended: X-Real-IP or earlier entries that the client wrote itself do not
     *    move an attacker to a fresh key. The proxy's X-Forwarded-Proto sets Secure on the cookie.
     */
    uint8_t *buf = malloc(1024U * 1024U);
    assert(buf != NULL);
    size_t blen = 0;

    for (int i = 0; i < 5; i++) {
        char spoof[160];
        (void)snprintf(spoof, sizeof(spoof),
                       "X-Real-IP: 203.0.113.%d\r\nX-Forwarded-For: 192.0.2.%d, 198.51.100.10\r\n", i + 1, i + 1);
        assert(http_call_raw(port, "POST", "/api/login", spoof,
                             "{\"username\":\"admin\",\"password\":\"wrong\"}",
                             buf, 8192U, &blen) == 401);
    }
    /* Attacker IP is locked out, whatever it claims in the headers it controls... */
    assert(http_call_raw(port, "POST", "/api/login",
                         "X-Real-IP: 203.0.113.99\r\nX-Forwarded-For: 198.51.100.10\r\n",
                         "{\"username\":\"admin\",\"password\":\"prod-secret-pass\"}",
                         buf, 8192U, &blen) == 429);
    /* ...a proxy that only sends X-Real-IP is still honoured when there is no X-Forwarded-For... */
    assert(http_call_raw(port, "POST", "/api/login",
                         "X-Real-IP: 198.51.100.10\r\n",
                         "{\"username\":\"admin\",\"password\":\"prod-secret-pass\"}",
                         buf, 8192U, &blen) == 429);
    /* ...while legitimate admin from another IP via reverse proxy still logs in and receives Secure cookie */
    assert(http_call_raw(port, "POST", "/api/login",
                         "X-Forwarded-For: 1.1.1.1, 198.51.100.20\r\nX-Forwarded-Proto: https\r\n",
                         "{\"username\":\"admin\",\"password\":\"prod-secret-pass\"}",
                         buf, 8192U, &blen) == 200);
    buf[blen < 8192U ? blen : 8191U] = '\0';
    assert(strstr((const char *)buf, "; Secure;") != NULL);

    /* Extract admin session cookie */
    char sid[96] = "";
    const char *ck = strstr((const char *)buf, "culse_sid=");
    assert(ck != NULL);
    ck += 10;
    const char *cend = strchr(ck, ';');
    assert(cend != NULL && (size_t)(cend - ck) < sizeof(sid));
    memcpy(sid, ck, (size_t)(cend - ck));
    sid[cend - ck] = '\0';

    /* 2. webhook_secret + expiry_warn_days persist via /api/admin/settings without leaking plaintext */
    char resp[16384];
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"webhook_secret\":\"whsec_top_secret\",\"expiry_warn_days\":7}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"webhook_secret_set\":true") != NULL);
    assert(strstr(resp, "\"expiry_warn_days\":7") != NULL);
    assert(strstr(resp, "whsec_top_secret") == NULL);
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "webhook_secret") == NULL && strstr(resp, "expiry_warn_days") == NULL);

#if CULSE_HAVE_SQLITE3
    /* 3. Streaming backup > 300 KiB returns full valid SQLite file (not JSON fallback) */
    char ck_hdr[160];
    (void)snprintf(ck_hdr, sizeof(ck_hdr), "Cookie: culse_sid=%s\r\n", sid);
    assert(http_call_raw(port, "GET", "/api/admin/backup", ck_hdr, NULL,
                         buf, 1024U * 1024U, &blen) == 200);
    culse_http_resp_t bresp;
    assert(culse_http_parse_response((const char *)buf, blen, &bresp) == 0);
    const char *ct = NULL;
    size_t ct_len = 0;
    assert(culse_http_header_get(bresp.headers, bresp.num_headers, "Content-Type", &ct, &ct_len));
    assert(ct_len == 24U && memcmp(ct, "application/octet-stream", 24U) == 0);
    size_t body_bytes = blen - bresp.head_len;
    assert(body_bytes > 300000U);
    assert(memcmp(buf + bresp.head_len, "SQLite format 3\0", 16U) == 0);
#endif

    /* 3b. Authenticated GET /api/agent/ip echoes agent egress IP (CF-Connecting-IP / X-Real-IP) */
    assert(http_call_raw(port, "GET", "/api/agent/ip", NULL, NULL, buf, 4096U, &blen) == 401);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"nat-1\",\"name\":\"NAT Node\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    char nat_tok[128] = "";
    take_token(resp, nat_tok, sizeof(nat_tok));
    char auth_hdr[320];
    (void)snprintf(auth_hdr, sizeof(auth_hdr),
                   "Authorization: Bearer %s\r\nCF-Connecting-IP: 198.51.100.77\r\nX-Real-IP: 198.51.100.88\r\n",
                   nat_tok);
    assert(http_call_raw(port, "GET", "/api/agent/ip", auth_hdr, NULL, buf, 4096U, &blen) == 200);
    buf[blen < 4096U ? blen : 4095U] = '\0';
    assert(strstr((const char *)buf, "{\"ip\":\"198.51.100.77\"}") != NULL);
    (void)snprintf(auth_hdr, sizeof(auth_hdr),
                   "Authorization: Bearer %s\r\nX-Real-IP: 198.51.100.88\r\n",
                   nat_tok);
    assert(http_call_raw(port, "GET", "/api/agent/ip", auth_hdr, NULL, buf, 4096U, &blen) == 200);
    buf[blen < 4096U ? blen : 4095U] = '\0';
    assert(strstr((const char *)buf, "{\"ip\":\"198.51.100.88\"}") != NULL);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);

    /* 3c. Sub-MiB ZRAM usage projects exact byte counts, and ping projection filters/orders by config */
    {
        culse_node_live_t *nlv = culse_hub_find_live(hub, "nat-1", true);
        assert(nlv != NULL);
        nlv->presence = CULSE_NODE_ONLINE;
        nlv->has_metrics = true;
        nlv->metrics.zram_orig_bytes = 188416ULL;
        nlv->metrics.zram_compr_bytes = 7065ULL;
        nlv->metrics.zram_total_bytes = 2048ULL * 1024ULL * 1024ULL;
        /* Configured targets: id=5 (enabled), id=3 (disabled), id=1 (enabled); live holds 1, 99(deleted), 3, 5 */
        culse_config_t *pcfg = culse_hub_config(hub);
        pcfg->ping_count = 3U;
        pcfg->pings[0] = (culse_ping_cfg_t){ .id = 5U, .name = "five", .host = "192.0.2.5", .port = 443U, .interval_sec = 30U, .enabled = true };
        pcfg->pings[1] = (culse_ping_cfg_t){ .id = 3U, .name = "off",  .host = "192.0.2.3", .port = 443U, .interval_sec = 30U, .enabled = false };
        pcfg->pings[2] = (culse_ping_cfg_t){ .id = 1U, .name = "one",  .host = "192.0.2.1", .port = 443U, .interval_sec = 30U, .enabled = true };
        nlv->ping_count = 4U;
        nlv->pings[0] = (culse_ping_sample_t){ .target_id = 1U,  .rtt_us = 12000U, .ok = 1U };
        nlv->pings[1] = (culse_ping_sample_t){ .target_id = 99U, .rtt_us = 5000U,  .ok = 1U };
        nlv->pings[2] = (culse_ping_sample_t){ .target_id = 3U,  .rtt_us = 7000U,  .ok = 1U };
        nlv->pings[3] = (culse_ping_sample_t){ .target_id = 5U,  .rtt_us = 25000U, .ok = 1U };
        char *gjson = culse_proj_state_json(hub, false);
        assert(gjson != NULL);
        assert(strstr(gjson, "\"zram_orig_mb\":0") != NULL);
        assert(strstr(gjson, "\"zram_orig_bytes\":188416") != NULL);
        assert(strstr(gjson, "\"zram_compr_bytes\":7065") != NULL);
        assert(strstr(gjson, "\"zram_total_mb\":2048") != NULL);
        assert(strstr(gjson, "\"target_id\":99") == NULL && strstr(gjson, "\"target_id\":3") == NULL);
        const char *p5 = strstr(gjson, "\"target_id\":5");
        const char *p1 = strstr(gjson, "\"target_id\":1");
        assert(p5 != NULL && p1 != NULL && p5 < p1);
        free(gjson);
        pcfg->ping_count = 0U;
    }

    /* 4. Expiry reminder alerts trigger once per node within [0, expiry_warn_days] */
    culse_config_t *cfg = culse_hub_config(hub);
    cfg->expiry_warn_days = 7U;
    cfg->node_count = 3U;
    culse_node_cfg_init(&cfg->nodes[0], "exp-soon");
    strcpy(cfg->nodes[0].expires_at, "2026-04-05"); /* 4 days away -> alert */
    culse_node_cfg_init(&cfg->nodes[1], "exp-far");
    strcpy(cfg->nodes[1].expires_at, "2026-05-01"); /* 30 days away -> skip */
    culse_node_cfg_init(&cfg->nodes[2], "exp-past");
    strcpy(cfg->nodes[2].expires_at, "2026-03-30"); /* already past -> skip */
    /* Clear alert destinations so async dispatch is a safe no-op during unit test */
    cfg->webhook_url[0] = '\0';
    auth->telegram_bot_token[0] = '\0';
    assert(culse_hub_check_expiry_alerts(hub, "2026-04-01") == 1U);
    /* Second check on same expiry date does not duplicate */
    assert(culse_hub_check_expiry_alerts(hub, "2026-04-02") == 0U);
    /* Renewing to a new soon date triggers again once */
    strcpy(cfg->nodes[0].expires_at, "2026-04-07");
    assert(culse_hub_check_expiry_alerts(hub, "2026-04-02") == 1U);

    culse_hub_destroy(hub);
    free(buf);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

static void test_state_machines_and_security_hardening(void) {
    char dir[96];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_sm_%ld", (long)getpid());
    (void)mkdir(dir, 0700);
    char ini_path[144], db_path[144], sec_path[144];
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(db_path,  sizeof(db_path),  "%s/culse.db", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    write_ini(ini_path, db_path, sec_path, "");

    /* 1. Auth rate-limit lockout eviction immunity + atomic set_password rollback */
    {
        culse_auth_t a;
        culse_auth_init(&a, sec_path);
        a.argon2_mem_kib = 1024U;
        a.argon2_passes = 2U;
        assert(culse_auth_load_or_bootstrap(&a, "init-pass-123", NULL, 0U) == CULSE_OK);

        char sid_ok[CULSE_SID_HEX_LEN + 1U];
        assert(culse_auth_login(&a, "198.51.100.2", "admin", "init-pass-123", sid_ok) == CULSE_OK);
        assert(culse_auth_verify_session(&a, sid_ok));

        /* Lock out 198.51.100.1 */
        char dummy[CULSE_SID_HEX_LEN + 1U];
        for (int i = 0; i < 5; i++) {
            assert(culse_auth_login(&a, "198.51.100.1", "admin", "bad", dummy) == CULSE_ERR_AUTH);
        }
        assert(culse_auth_login(&a, "198.51.100.1", "admin", "init-pass-123", dummy) == CULSE_ERR_LIMIT);

        /* Rotate 64 other IPs with 1 failure each — must NOT evict the locked IP */
        for (int i = 0; i < 64; i++) {
            char ip[32];
            (void)snprintf(ip, sizeof(ip), "198.51.101.%d", i + 1);
            assert(culse_auth_login(&a, ip, "admin", "bad", dummy) == CULSE_ERR_AUTH);
        }
        assert(culse_auth_login(&a, "198.51.100.1", "admin", "init-pass-123", dummy) == CULSE_ERR_LIMIT);

        /* Atomic password change rollback when secrets file cannot be saved */
        char saved_path[sizeof(a.secrets_path)];
        memcpy(saved_path, a.secrets_path, sizeof(saved_path));
        strcpy(a.secrets_path, "/tmp/culse_no_such_dir_xyz/secrets.ini");
        assert(culse_auth_set_password(&a, "new-pw-unsaved") == CULSE_ERR_IO);
        /* Existing session and old password must remain valid */
        assert(culse_auth_verify_session(&a, sid_ok));
        assert(culse_auth_login(&a, "198.51.100.2", "admin", "init-pass-123", dummy) == CULSE_OK);
        memcpy(a.secrets_path, saved_path, sizeof(saved_path));

        /* Constant-time logout clears only the matching session */
        culse_auth_logout(&a, sid_ok);
        assert(!culse_auth_verify_session(&a, sid_ok));
        assert(culse_auth_verify_session(&a, dummy));
        (void)unlink(sec_path);
    }

    /* 2. Incremental rollup preserves weighted averages & older buckets across prunes */
#if CULSE_HAVE_SQLITE3
    {
        culse_storage_t *db = NULL;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        int64_t t0 = 1796472000LL; /* hour-aligned */
        /* Two 10m buckets inside an old hour: 6 samples of cpu=100, and 2 samples of cpu=500 -> weighted avg = 200 */
        culse_metric_row_t rows[8];
        memset(rows, 0, sizeof(rows));
        for (int i = 0; i < 6; i++) {
            strcpy(rows[i].node_id, "w-1");
            rows[i].ts = t0 - 3600LL + (int64_t)i * 60LL;
            rows[i].cpu_permille = 100U;
        }
        for (int i = 0; i < 2; i++) {
            strcpy(rows[6 + i].node_id, "w-1");
            rows[6 + i].ts = t0 - 3000LL + (int64_t)i * 60LL;
            rows[6 + i].cpu_permille = 500U;
        }
        assert(culse_storage_flush_batch(db, rows, 8U, NULL, 0U, NULL, 0U) == CULSE_OK);
        assert(culse_storage_rollup_and_prune(db, t0) == CULSE_OK);

        /* Second incremental rollup 2 hours later keeps the weighted 1h bucket intact */
        assert(culse_storage_rollup_and_prune(db, t0 + 7200LL) == CULSE_OK);
        culse_hist_point_t pts[8];
        size_t cnt = 0;
        assert(culse_storage_query_metrics(db, "w-1", "1y", t0 + 7200LL, pts, 8U, &cnt) == CULSE_OK);
        assert(cnt == 1U && pts[0].cpu_avg == 200U && pts[0].cpu_min == 100U && pts[0].cpu_max == 500U);
        culse_storage_close(db);
        unlink_db(db_path);
    }

    /* 2b. Long ranges weigh hours by their probes: latency over the probes that answered, loss over
     *     all of them, and an hour that lost every probe pulls neither the mean nor the low to zero */
    {
        culse_storage_t *db = NULL;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        int64_t t0 = 1796472000LL; /* hour-aligned; the three hours before it share one 1y bucket */
        culse_ping_row_t pr[10];
        memset(pr, 0, sizeof(pr));
        size_t pn = 0;
        for (int i = 0; i < 10; i++) {
            /* hour A: four answers at 100 ms; hour B: two probes, both lost; hour C: two answers at 200 ms, two lost */
            int64_t base = (i < 4) ? t0 - 10800LL : (i < 6) ? t0 - 7200LL : t0 - 3600LL;
            int k = (i < 4) ? i : (i < 6) ? i - 4 : i - 6;
            bool ok = (i < 4) || (i >= 6 && k < 2);
            strcpy(pr[pn].node_id, "w-2");
            pr[pn].target_id = 1U;
            pr[pn].ts = base + (int64_t)k * 60LL;
            pr[pn].rtt_us = ok ? ((i < 4) ? 100000U : 200000U) : 0U;
            pr[pn].ok = ok ? 1U : 0U;
            pn++;
        }
        assert(culse_storage_flush_batch(db, NULL, 0U, pr, pn, NULL, 0U) == CULSE_OK);
        assert(culse_storage_rollup_and_prune(db, t0) == CULSE_OK);
        culse_ping_point_t pp[4];
        size_t pc = 0;
        assert(culse_storage_query_ping(db, "w-2", "1y", t0, pp, 4U, &pc) == CULSE_OK);
        assert(pc == 1U && pp[0].target_id == 1U);
        assert(pp[0].rtt_avg_us == 133333U); /* (4 x 100 + 2 x 200) / 6 answers */
        assert(pp[0].rtt_min_us == 100000U && pp[0].rtt_max_us == 200000U);
        assert(pp[0].loss_permille == 400U); /* 4 of 10 probes lost */
        culse_storage_close(db);
        unlink_db(db_path);
    }
#endif

    /* 3. Hub HTTP/JSON/State-Machine hardening */
    assert(setenv("CULSE_ADMIN_PASSWORD", "sm-admin-secret", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "sm-admin-secret") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"sm-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* 3a. JSON depth > CULSE_MAX_JSON_DEPTH (16) rejected cleanly with 400 */
    char deep_json[256];
    size_t pos = 0;
    for (int i = 0; i < 20; i++) deep_json[pos++] = '[';
    deep_json[pos++] = '1';
    for (int i = 0; i < 20; i++) deep_json[pos++] = ']';
    deep_json[pos] = '\0';
    assert(http_call(port, "POST", "/api/admin/nodes", sid, deep_json,
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(strstr(resp, "bad_json") != NULL);

    /* 3b. Invalid node_id with '/' or '..' rejected with 400 */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"bad/slash\",\"name\":\"Bad\"}",
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"..\",\"name\":\"Bad\"}",
                     resp, sizeof(resp), NULL, 0U) == 400);

    /* 3c. Secrets CR/LF injection stripped before persisting to secrets.ini */
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"webhook_secret\":\"ok\\r\\nX-Evil: 1\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(strcmp(culse_hub_auth(hub)->webhook_secret, "okX-Evil: 1") == 0);

    /* 3d. Strict HTTP Content-Length / Transfer-Encoding & pipelined draining state safety */
    {
        culse_conn_t *c = NULL;
        uint8_t rbuf[4096];
        size_t got = 0;

        /* Transfer-Encoding rejected */
        assert(culse_conn_connect("127.0.0.1", port, false, 2000U, &c) == CULSE_OK);
        const char *te_req = "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        assert(culse_conn_write_all(c, (const uint8_t *)te_req, strlen(te_req)) == CULSE_OK);
        got = 0;
        while (got + 1U < sizeof(rbuf)) {
            ssize_t n = culse_conn_read(c, rbuf + got, sizeof(rbuf) - 1U - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        culse_conn_close(c);
        culse_http_resp_t hr;
        assert(culse_http_parse_response((const char *)rbuf, got, &hr) == CULSE_HTTP_OK && hr.status_code == 400);

        /* Duplicate Content-Length rejected */
        assert(culse_conn_connect("127.0.0.1", port, false, 2000U, &c) == CULSE_OK);
        const char *dup_cl = "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
        assert(culse_conn_write_all(c, (const uint8_t *)dup_cl, strlen(dup_cl)) == CULSE_OK);
        got = 0;
        while (got + 1U < sizeof(rbuf)) {
            ssize_t n = culse_conn_read(c, rbuf + got, sizeof(rbuf) - 1U - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        culse_conn_close(c);
        assert(culse_http_parse_response((const char *)rbuf, got, &hr) == CULSE_HTTP_OK && hr.status_code == 400);

        /* Pipelined 2nd HTTP request must NOT be executed after 1st response enters DRAINING */
        assert(culse_conn_connect("127.0.0.1", port, false, 2000U, &c) == CULSE_OK);
        const char *pipe_req =
            "GET /api/state HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
            "GET /api/state HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        assert(culse_conn_write_all(c, (const uint8_t *)pipe_req, strlen(pipe_req)) == CULSE_OK);
        got = 0;
        while (got + 1U < sizeof(rbuf)) {
            ssize_t n = culse_conn_read(c, rbuf + got, sizeof(rbuf) - 1U - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        rbuf[got] = '\0';
        culse_conn_close(c);
        assert(culse_http_parse_response((const char *)rbuf, got, &hr) == CULSE_HTTP_OK && hr.status_code == 200);
        /* Exactly one HTTP/1.1 response header in the stream */
        assert(strstr((const char *)rbuf + hr.head_len, "HTTP/1.1 ") == NULL);
    }

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

typedef struct {
    int                   lfd;
    uint16_t              port;
    volatile sig_atomic_t stop;
    pthread_mutex_t       mu;
    unsigned              count;
    char                  last_body[1024];
} wh_capture_t;

static void *wh_capture_thread(void *arg) {
    wh_capture_t *wh = (wh_capture_t *)arg;
    while (!wh->stop) {
        struct pollfd pfd = { .fd = wh->lfd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int fd = accept(wh->lfd, NULL, NULL);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char req[4096];
        size_t got = 0;
        size_t expect_total = 0;
        while (got + 1U < sizeof(req)) {
            ssize_t n = recv(fd, req + got, sizeof(req) - 1U - got, 0);
            if (n <= 0) break;
            got += (size_t)n;
            req[got] = '\0';
            if (expect_total == 0U) {
                char *hend = strstr(req, "\r\n\r\n");
                if (hend != NULL) {
                    size_t hlen = (size_t)(hend - req) + 4U;
                    size_t clen = 0;
                    const char *cl = strstr(req, "Content-Length:");
                    if (cl != NULL && cl < hend) {
                        clen = (size_t)strtoul(cl + 15, NULL, 10);
                    }
                    expect_total = hlen + clen;
                }
            }
            if (expect_total > 0U && got >= expect_total) break;
        }
        const char *body = strstr(req, "\r\n\r\n");
        pthread_mutex_lock(&wh->mu);
        wh->count++;
        if (body != NULL) {
            body += 4;
            size_t blen = strlen(body);
            if (blen >= sizeof(wh->last_body)) blen = sizeof(wh->last_body) - 1U;
            memcpy(wh->last_body, body, blen);
            wh->last_body[blen] = '\0';
        }
        pthread_mutex_unlock(&wh->mu);

        static const char ok_resp[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        srv_send(fd, ok_resp, sizeof(ok_resp) - 1U);
        close(fd);
    }
    return NULL;
}

static unsigned wh_capture_count(wh_capture_t *wh) {
    pthread_mutex_lock(&wh->mu);
    unsigned n = wh->count;
    pthread_mutex_unlock(&wh->mu);
    return n;
}

static culse_conn_t *open_agent_ws_raw(uint16_t port, const char *token) {
    culse_conn_t *c = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 2000U, &c) == CULSE_OK);
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET /ws/agent HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "User-Agent: " CULSE_USER_AGENT "\r\n"
                     "Authorization: Bearer %s\r\n"
                     "\r\n",
                     port, token);
    assert(n > 0 && (size_t)n < sizeof(req));
    assert(culse_conn_write_all(c, (const uint8_t *)req, (size_t)n) == CULSE_OK);

    uint8_t rbuf[512];
    size_t got = 0;
    while (got + 1U < sizeof(rbuf)) {
        ssize_t r = culse_conn_read(c, rbuf + got, sizeof(rbuf) - 1U - got);
        assert(r > 0);
        got += (size_t)r;
        rbuf[got] = '\0';
        if (strstr((const char *)rbuf, "\r\n\r\n") != NULL) break;
    }
    assert(strncmp((const char *)rbuf, "HTTP/1.1 101 ", 13U) == 0);
    return c;
}

static void wait_node_online_state(uint16_t port, const char *sid, const char *node_id, bool want_online) {
    char resp[16384];
    for (int i = 0; i < 60; i++) {
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *nodes = yyjson_obj_get(yyjson_doc_get_root(doc), "nodes");
        assert(yyjson_is_arr(nodes));
        bool matched = false;
        size_t idx, max;
        yyjson_val *nv;
        yyjson_arr_foreach(nodes, idx, max, nv) {
            const char *id = yyjson_get_str(yyjson_obj_get(nv, "id"));
            if (id != NULL && strcmp(id, node_id) == 0) {
                if (yyjson_get_bool(yyjson_obj_get(nv, "online")) == want_online) {
                    matched = true;
                }
                break;
            }
        }
        yyjson_doc_free(doc);
        if (matched) return;
        sleep_ms(50);
    }
    assert(0 && "timed out waiting for expected node online state");
}

/*
 * Regression suite for culse_node_presence_t and alert grace-window transitions:
 *   - NEVER_SEEN (never reported, also after a restart) stays silent past offline_grace_sec;
 *     a node that did report starts a restarted hub in grace (see last-seen+start-grace)
 *   - NEVER_SEEN -> ONLINE
 *   - ONLINE -> OFFLINE_GRACE -> ONLINE resets offline_since_ms (zero spurious offline alert)
 *   - Live agent replacement stays ONLINE without entering OFFLINE_GRACE
 *   - ONLINE -> OFFLINE_GRACE -> OFFLINE_ALERTED fires strictly once after grace
 *   - OFFLINE_ALERTED -> ONLINE recovers cleanly and resets state for subsequent grace cycles
 */
static void test_presence_and_grace_alerts(void) {
    char dir[96];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_grace_%ld", (long)getpid());
    (void)mkdir(dir, 0700);
    char ini_path[144], db_path[144], sec_path[144];
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(db_path,  sizeof(db_path),  "%s/culse.db", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    write_ini(ini_path, db_path, sec_path, "");

    /* Start loopback webhook receiver */
    wh_capture_t wh;
    memset(&wh, 0, sizeof(wh));
    assert(pthread_mutex_init(&wh.mu, NULL) == 0);
    wh.lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(wh.lfd >= 0);
    int one = 1;
    (void)setsockopt(wh.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in waddr;
    memset(&waddr, 0, sizeof(waddr));
    waddr.sin_family = AF_INET;
    waddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    waddr.sin_port = 0;
    assert(bind(wh.lfd, (struct sockaddr *)&waddr, sizeof(waddr)) == 0);
    assert(listen(wh.lfd, 16) == 0);
    socklen_t wlen = sizeof(waddr);
    assert(getsockname(wh.lfd, (struct sockaddr *)&waddr, &wlen) == 0);
    wh.port = ntohs(waddr.sin_port);

    pthread_t wth;
    assert(pthread_create(&wth, NULL, wh_capture_thread, &wh) == 0);

    /* Seed config with offline_grace_sec = 2, webhook_url, and one NEVER_SEEN node */
    culse_config_t seed;
    culse_config_init_defaults(&seed);
    seed.offline_grace_sec = 2U;
    (void)snprintf(seed.webhook_url, sizeof(seed.webhook_url), "http://127.0.0.1:%u/hook", wh.port);
    seed.node_count = 1U;
    culse_node_cfg_init(&seed.nodes[0], "never-1");
    seed_db_config(db_path, &seed);

    assert(setenv("CULSE_ADMIN_PASSWORD", "grace-admin-secret", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "grace-admin-secret") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    /* Verify seeded NEVER_SEEN state before loop starts */
    culse_node_live_t *never_lv = culse_hub_find_live(hub, "never-1", false);
    assert(never_lv != NULL);
    assert(never_lv->presence == CULSE_NODE_NEVER_SEEN);
    assert(never_lv->offline_since_ms == 0ULL);
    assert(!culse_node_is_online(never_lv));

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96], tok[128];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"grace-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"grace-1\",\"name\":\"Grace Node\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, tok, sizeof(tok));
    wait_node_online_state(port, sid, "grace-1", false);

    /* 1. NEVER_SEEN -> ONLINE */
    culse_conn_t *ws1 = open_agent_ws_raw(port, tok);
    wait_node_online_state(port, sid, "grace-1", true);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_node_live_t *lv = culse_hub_find_live(hub, "grace-1", false);
    assert(lv != NULL && lv->presence == CULSE_NODE_ONLINE && lv->offline_since_ms == 0ULL);
    assert(culse_node_is_online(lv));

    /* 2. ONLINE -> OFFLINE_GRACE -> ONLINE within grace window resets offline_since_ms */
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    culse_conn_close(ws1);
    ws1 = NULL;
    wait_node_online_state(port, sid, "grace-1", false);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_OFFLINE_GRACE);
    assert(lv->offline_since_ms > 0ULL);
    assert(!culse_node_is_online(lv));

    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    culse_conn_t *ws2 = open_agent_ws_raw(port, tok);
    wait_node_online_state(port, sid, "grace-1", true);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_ONLINE);
    assert(lv->offline_since_ms == 0ULL);

    /* 3. Live replacement stays ONLINE; waiting past original grace window fires ZERO alerts */
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    culse_conn_t *ws3 = open_agent_ws_raw(port, tok);
    culse_conn_close(ws2);
    ws2 = NULL;
    sleep_ms(2200);
    assert(wh_capture_count(&wh) == 0U);
    wait_node_online_state(port, sid, "grace-1", true);

    /* 4. ONLINE -> OFFLINE_GRACE -> OFFLINE_ALERTED fires strictly ONCE after grace */
    culse_conn_close(ws3);
    ws3 = NULL;
    wait_node_online_state(port, sid, "grace-1", false);

    bool alerted = false;
    for (int i = 0; i < 80; i++) {
        if (wh_capture_count(&wh) >= 1U) {
            alerted = true;
            break;
        }
        sleep_ms(50);
    }
    assert(alerted);
    /* Remain offline for additional housekeeping ticks: must NOT re-fire */
    sleep_ms(500);
    assert(wh_capture_count(&wh) == 1U);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_OFFLINE_ALERTED);
    assert(lv->offline_since_ms == 0ULL);
    assert(!culse_node_is_online(lv));
    assert(never_lv->presence == CULSE_NODE_NEVER_SEEN && never_lv->offline_since_ms == 0ULL);

    pthread_mutex_lock(&wh.mu);
    assert(strstr(wh.last_body, "\"event\":\"node_offline\"") != NULL);
    assert(strstr(wh.last_body, "\"node_id\":\"grace-1\"") != NULL);
    pthread_mutex_unlock(&wh.mu);

    /* 5. OFFLINE_ALERTED -> ONLINE recovers cleanly without re-firing; fresh grace cycle works */
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    culse_conn_t *ws4 = open_agent_ws_raw(port, tok);
    wait_node_online_state(port, sid, "grace-1", true);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_ONLINE && lv->offline_since_ms == 0ULL);
    assert(wh_capture_count(&wh) == 1U);

    /* Transient disconnect & reconnect after recovery must again be smoothed by fresh grace window */
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    culse_conn_close(ws4);
    ws4 = NULL;
    wait_node_online_state(port, sid, "grace-1", false);
    culse_conn_t *ws5 = open_agent_ws_raw(port, tok);
    wait_node_online_state(port, sid, "grace-1", true);
    sleep_ms(2200);
    assert(wh_capture_count(&wh) == 1U);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_ONLINE && lv->offline_since_ms == 0ULL);
    culse_conn_close(ws5);

    culse_hub_destroy(hub);
    /* Allow any detached alert thread to finish cleanup before shutting down webhook listener */
    sleep_ms(50);
    wh.stop = 1;
    (void)pthread_join(wth, NULL);
    close(wh.lfd);
    pthread_mutex_destroy(&wh.mu);

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

static uint16_t pick_closed_loopback_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    assert(bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    socklen_t slen = sizeof(sin);
    assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
    uint16_t p = ntohs(sin.sin_port);
    close(fd);
    assert(p > 0U);
    return p;
}

static void ws_read_live_snapshot(uint16_t port, const char *cookie, char *out, size_t out_cap) {
    culse_conn_t *c = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 3000U, &c) == CULSE_OK);
    char key[CULSE_WS_KEY_B64_LEN + 1U];
    assert(culse_ws_make_client_key(key, sizeof(key)) == CULSE_OK);
    char req[512];
    int rn = snprintf(req, sizeof(req),
                      "GET /ws/live HTTP/1.1\r\n"
                      "Host: 127.0.0.1:%u\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "%s%s%s\r\n",
                      port, key,
                      (cookie && cookie[0]) ? "Cookie: culse_sid=" : "",
                      (cookie && cookie[0]) ? cookie : "",
                      (cookie && cookie[0]) ? "\r\n" : "");
    assert(rn > 0 && (size_t)rn < sizeof(req));
    assert(culse_conn_write_all(c, (const uint8_t *)req, (size_t)rn) == CULSE_OK);

    uint8_t buf[65536];
    size_t got = 0;
    culse_http_resp_t hr;
    int head_rc = 1;
    while (got < sizeof(buf)) {
        ssize_t n = culse_conn_read(c, buf + got, sizeof(buf) - got);
        assert(n > 0);
        got += (size_t)n;
        head_rc = culse_http_parse_response((const char *)buf, got, &hr);
        if (head_rc <= 0) break;
    }
    assert(head_rc == 0 && hr.status_code == 101);
    size_t rem = got - hr.head_len;
    memmove(buf, buf + hr.head_len, rem);
    got = rem;

    culse_ws_frame_t f;
    for (int tries = 0; tries < 40; tries++) {
        culse_ws_dec_status_t st = culse_ws_decode_frame(buf, got, false, &f);
        if (st == CULSE_WS_DEC_OK) {
            assert(f.opcode == CULSE_WS_OP_TEXT && f.payload_len + 1U <= out_cap);
            memcpy(out, buf + f.header_len, f.payload_len);
            out[f.payload_len] = '\0';
            culse_conn_close(c);
            return;
        }
        assert(st == CULSE_WS_DEC_NEED_MORE);
        ssize_t n = culse_conn_read(c, buf + got, sizeof(buf) - got);
        assert(n > 0);
        got += (size_t)n;
    }
    culse_conn_close(c);
    assert(0);
}

/*
 * Verifies:
 *   1. Server-side pings[].hist ring buffer is seeded from SQLite ping_1m on Hub startup
 *      (last 24 1-minute buckets, oldest -> newest, -1 for loss), emitted on HTTP /api/state
 *      and omitted on WS /ws/live.
 *   2. Hub version is Admin-only on both HTTP /api/state and WS /ws/live.
 *   3. Editing an existing TCPing target (keeping id) preserves SQLite ping_1m/ping_1h history
 *      and immediately pushes updated PING_CONFIG to connected agents (resetting long intervals).
 */
static void test_ping_history_and_edit_redispatch(void) {
#if CULSE_HAVE_SQLITE3
    long pid = (long)getpid();
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_phist_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    (void)mkdir(dir, 0700);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);

    write_ini(ini_path, db_path, sec_path, NULL);

    uint16_t closed_port = pick_closed_loopback_port();
    int64_t now = (int64_t)time(NULL);
    int64_t base_min = ((now / 60LL) - 40LL) * 60LL; /* 40..13 minutes ago, safely within 1h window */

    /* Seed SQLite with node + token hash + 2 TCPing targets + 28 ping_1m buckets (and 1h rollup) */
    char node_tok[128];
    uint8_t node_hash[CULSE_HASH_BYTES];
    assert(culse_auth_new_node_token(node_tok, sizeof(node_tok), node_hash) == CULSE_OK);

    {
        culse_storage_t *db = NULL;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        culse_config_t *cfg = calloc(1U, sizeof(*cfg));
        assert(cfg != NULL);
        culse_config_init_defaults(cfg);
        cfg->ping_count = 2U;
        cfg->pings[0] = (culse_ping_cfg_t){
            .id = 1U, .name = "OrigTarget", .host = "127.0.0.1",
            .port = closed_port, .interval_sec = 3600U, .enabled = true
        };
        cfg->pings[1] = (culse_ping_cfg_t){
            .id = 2U, .name = "DropTarget", .host = "127.0.0.1",
            .port = closed_port, .interval_sec = 3600U, .enabled = true
        };
        assert(culse_storage_pings_save(db, cfg) == CULSE_OK);

        culse_node_cfg_t nd;
        culse_node_cfg_init(&nd, "hist-1");
        strcpy(nd.name, "History Node");
        assert(culse_storage_node_save(db, &nd, node_hash) == CULSE_OK);

        culse_ping_row_t rows[30];
        memset(rows, 0, sizeof(rows));
        for (int k = 0; k < 28; k++) {
            strcpy(rows[k].node_id, "hist-1");
            rows[k].target_id = 1U;
            rows[k].ts = base_min + (int64_t)k * 60LL;
            if (k == 25) {
                rows[k].rtt_us = 0U;
                rows[k].ok = 0U;
            } else if (k == 27) {
                rows[k].rtt_us = 37400U; /* rounds to 37 ms */
                rows[k].ok = 1U;
            } else {
                rows[k].rtt_us = (uint32_t)(10 + k) * 1000U;
                rows[k].ok = 1U;
            }
        }
        for (int k = 0; k < 2; k++) {
            strcpy(rows[28 + k].node_id, "hist-1");
            rows[28 + k].target_id = 2U;
            rows[28 + k].ts = base_min + (int64_t)k * 60LL;
            rows[28 + k].rtt_us = 50000U;
            rows[28 + k].ok = 1U;
        }
        assert(culse_storage_flush_batch(db, NULL, 0U, rows, 30U, NULL, 0U) == CULSE_OK);
        assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK);
        free(cfg);
        culse_storage_close(db);
    }

    assert(setenv("CULSE_ADMIN_PASSWORD", "HistPass_2026!", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "HistPass_2026!") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    static char resp[65536];
    char sid[128];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"HistPass_2026!\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* 1. Before any agent connects: HTTP /api/state MUST already have seeded 24-bucket hist & omit version for guest */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    {
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *root = yyjson_doc_get_root(doc);
        assert(yyjson_obj_get(root, "version") == NULL); /* guest omits version */
        yyjson_val *nodes = yyjson_obj_get(root, "nodes");
        assert(yyjson_arr_size(nodes) == 1U);
        yyjson_val *pings = yyjson_obj_get(yyjson_arr_get_first(nodes), "pings");
        assert(yyjson_arr_size(pings) == 2U);

        yyjson_val *p0 = yyjson_arr_get(pings, 0U);
        assert(yyjson_get_uint(yyjson_obj_get(p0, "target_id")) == 1U);
        assert(yyjson_get_bool(yyjson_obj_get(p0, "ok")) == true);
        yyjson_val *hist = yyjson_obj_get(p0, "hist");
        assert(yyjson_is_arr(hist) && yyjson_arr_size(hist) == CULSE_PING_HIST_CAP);
        /* Oldest retained bucket is k=4 (14ms), k=25 (index 21) is -1, newest k=27 (index 23) is 37 */
        assert(yyjson_get_sint(yyjson_arr_get(hist, 0U)) == 14);
        assert(yyjson_get_sint(yyjson_arr_get(hist, 21U)) == -1);
        assert(yyjson_get_sint(yyjson_arr_get(hist, 23U)) == 37);

        yyjson_val *p1 = yyjson_arr_get(pings, 1U);
        assert(yyjson_get_uint(yyjson_obj_get(p1, "target_id")) == 2U);
        yyjson_val *hist1 = yyjson_obj_get(p1, "hist");
        assert(yyjson_is_arr(hist1) && yyjson_arr_size(hist1) == 2U);
        yyjson_doc_free(doc);
    }

    /* 2. Admin HTTP /api/state includes version; WS /ws/live omits hist (and omits version for guest, includes for admin) */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    {
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        const char *ver = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), "version"));
        assert(ver != NULL && strcmp(ver, CULSE_VERSION) == 0);
        yyjson_doc_free(doc);
    }
    ws_read_live_snapshot(port, NULL, resp, sizeof(resp));
    {
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *root = yyjson_doc_get_root(doc);
        assert(yyjson_obj_get(root, "version") == NULL);
        yyjson_val *pings = yyjson_obj_get(yyjson_arr_get_first(yyjson_obj_get(root, "nodes")), "pings");
        assert(yyjson_arr_size(pings) == 2U);
        assert(yyjson_obj_get(yyjson_arr_get_first(pings), "hist") == NULL);
        yyjson_doc_free(doc);
    }
    ws_read_live_snapshot(port, sid, resp, sizeof(resp));
    {
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *root = yyjson_doc_get_root(doc);
        const char *ver = yyjson_get_str(yyjson_obj_get(root, "version"));
        assert(ver != NULL && strcmp(ver, CULSE_VERSION) == 0);
        yyjson_val *pings = yyjson_obj_get(yyjson_arr_get_first(yyjson_obj_get(root, "nodes")), "pings");
        assert(yyjson_obj_get(yyjson_arr_get_first(pings), "hist") == NULL);
        yyjson_doc_free(doc);
    }

    /* 3. Drop target #2 -> verify live pings & hist for #2 are pruned while #1 keeps its 24-bucket hist */
    char pbody[512];
    (void)snprintf(pbody, sizeof(pbody),
                   "{\"targets\":[{\"id\":1,\"name\":\"OrigTarget\",\"host\":\"127.0.0.1\","
                   "\"port\":%u,\"interval_sec\":3600,\"enabled\":true}]}",
                   (unsigned)closed_port);
    assert(http_call(port, "POST", "/api/admin/pings", sid, pbody, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"target_id\":2") == NULL && strstr(resp, "\"target_id\":1") != NULL);

    /* 4. Connect real agent -> target #1 (closed_port, 3600s interval) immediately probes & fails -> hist appends -1 */
    agent_run_ctx_t actx;
    memset(&actx, 0, sizeof(actx));
    (void)snprintf(actx.url, sizeof(actx.url), "ws://127.0.0.1:%u/ws/agent", port);
    strcpy(actx.token, node_tok);
    pthread_t ath;
    assert(pthread_create(&ath, NULL, agent_thread_fn, &actx) == 0);

    bool saw_fail = false;
    for (int i = 0; i < 60; i++) {
        assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *node = yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(doc), "nodes"));
        yyjson_val *p0 = yyjson_arr_get_first(yyjson_obj_get(node, "pings"));
        if (yyjson_get_bool(yyjson_obj_get(node, "online")) &&
            p0 != NULL && !yyjson_get_bool(yyjson_obj_get(p0, "ok"))) {
            yyjson_val *hist = yyjson_obj_get(p0, "hist");
            assert(yyjson_is_arr(hist) && yyjson_arr_size(hist) == CULSE_PING_HIST_CAP);
            assert(yyjson_get_sint(yyjson_arr_get_last(hist)) == -1);
            saw_fail = true;
            yyjson_doc_free(doc);
            break;
        }
        yyjson_doc_free(doc);
        sleep_ms(100);
    }
    assert(saw_fail);

    /* 5. Edit existing target #1 (keep id=1, change name/port->hub_port/interval->5):
     *    - Must preserve SQLite ping_1m & ping_1h history for target #1
     *    - Must immediately push PING_CONFIG to agent (agent must NOT wait 3600s!) and flip ok -> true */
    (void)snprintf(pbody, sizeof(pbody),
                   "{\"targets\":[{\"id\":1,\"name\":\"EditedProbe\",\"host\":\"127.0.0.1\","
                   "\"port\":%u,\"interval_sec\":5,\"enabled\":true}]}",
                   (unsigned)port);
    assert(http_call(port, "POST", "/api/admin/pings", sid, pbody, resp, sizeof(resp), NULL, 0U) == 200);

    /* Confirm target metadata updated & SQLite history preserved */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"id\":1,\"name\":\"EditedProbe\"") != NULL);
    assert(strstr(resp, "\"interval_sec\":5") != NULL);

    assert(http_call(port, "GET", "/api/nodes/hist-1/history?range=1h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"target_id\":1") != NULL);
    assert(http_call(port, "GET", "/api/nodes/hist-1/history?range=7d", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"target_id\":1") != NULL);

    /* Connected agent must immediately probe the new port and report ok:true + non-negative hist tail */
    bool saw_recovered = false;
    for (int i = 0; i < 60; i++) {
        assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
        assert(doc != NULL);
        yyjson_val *node = yyjson_arr_get_first(yyjson_obj_get(yyjson_doc_get_root(doc), "nodes"));
        yyjson_val *p0 = yyjson_arr_get_first(yyjson_obj_get(node, "pings"));
        if (p0 != NULL && yyjson_get_bool(yyjson_obj_get(p0, "ok"))) {
            yyjson_val *hist = yyjson_obj_get(p0, "hist");
            assert(yyjson_is_arr(hist) && yyjson_arr_size(hist) == CULSE_PING_HIST_CAP);
            assert(yyjson_get_sint(yyjson_arr_get_last(hist)) >= 0);
            saw_recovered = true;
            yyjson_doc_free(doc);
            break;
        }
        yyjson_doc_free(doc);
        sleep_ms(100);
    }
    assert(saw_recovered);

    actx.stop = 1;
    (void)pthread_join(ath, NULL);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

/* n copies of U+4E2D (3 bytes each) */
static void cjk_text(char *out, size_t cap, size_t n) {
    assert(n * 3U + 1U <= cap);
    for (size_t i = 0; i < n; i++) memcpy(out + i * 3U, "\xe4\xb8\xad", 3U);
    out[n * 3U] = '\0';
}

/* One masked client frame, as an agent sends it */
static void ws_send_client_frame(culse_conn_t *c, uint8_t opcode, const uint8_t *pl, size_t len) {
    uint8_t frame[CULSE_WS_MAX_HDR_BYTES + 1024U];
    size_t flen = 0;
    assert(len <= 1024U);
    assert(culse_ws_encode_frame(opcode, true, true, pl, len, frame, sizeof(frame), &flen) == CULSE_OK);
    assert(culse_conn_write_all(c, frame, flen) == CULSE_OK);
}

static const char *json_node_str(yyjson_val *root, const char *node_id, const char *key) {
    yyjson_val *nodes = yyjson_obj_get(root, "nodes");
    size_t idx, max;
    yyjson_val *nv;
    yyjson_arr_foreach(nodes, idx, max, nv) {
        const char *id = yyjson_get_str(yyjson_obj_get(nv, "id"));
        if (id != NULL && strcmp(id, node_id) == 0) return yyjson_get_str(yyjson_obj_get(nv, key));
    }
    return NULL;
}

/*
 * Text limits: every bounded copy cuts on a UTF-8 character boundary, input that is not UTF-8 is
 * refused (HTTP 400, agent frame decode error), and text an older hub stored cut by bytes neither
 * breaks /api/state nor reaches it broken.
 */
static void test_utf8_text_limits(void) {
    /* Validation: overlong forms, surrogates, stray continuation bytes and cut sequences are not UTF-8 */
    assert(culse_utf8_valid("", 0U) && culse_utf8_valid("abc", 3U));
    assert(culse_utf8_valid("\xe4\xb8\xad\xf0\x9f\x98\x80", 7U));
    assert(!culse_utf8_valid("\xe4\xb8", 2U));
    assert(!culse_utf8_valid("\xc0\xaf", 2U));
    assert(!culse_utf8_valid("\xe0\x80\xaf", 3U));
    assert(!culse_utf8_valid("\xed\xa0\x80", 3U));
    assert(!culse_utf8_valid("\xf4\x90\x80\x80", 4U));
    assert(!culse_utf8_valid("\x80", 1U) && !culse_utf8_valid("\xff", 1U));

    /* Bounded copies stop before a character that does not fit, and the clean copy drops broken bytes */
    char three[16], out[8];
    cjk_text(three, sizeof(three), 3U);
    culse_strlcpy(out, sizeof(out), three);
    assert(strcmp(out, "\xe4\xb8\xad\xe4\xb8\xad") == 0);
    culse_strlcpy_clean(out, sizeof(out), three);
    assert(strcmp(out, "\xe4\xb8\xad\xe4\xb8\xad") == 0);
    culse_strlcpy_clean(out, sizeof(out), "a\xff" "b\xe4\xb8" "c\r\n");
    assert(strcmp(out, "abc") == 0);

    /* Wire: the encoder never sends a broken string, the decoder refuses one */
    culse_msg_hello_t hello, back;
    memset(&hello, 0, sizeof(hello));
    strcpy(hello.agent_ver, "0.1.9");
    strcpy(hello.os_full, "Deb\xff" "ian");
    uint8_t frame[1024];
    size_t flen = 0;
    culse_wire_hdr_t hdr;
    assert(culse_wire_encode_hello(1U, &hello, frame, sizeof(frame), &flen) == CULSE_OK);
    assert(culse_wire_decode_hello(frame, flen, &hdr, &back) == CULSE_OK);
    assert(strcmp(back.os_full, "Debian") == 0);
    uint8_t *os = memmem(frame, flen, "Debian", 6U);
    assert(os != NULL);
    os[3] = 0xffU;
    assert(culse_wire_decode_hello(frame, flen, &hdr, &back) == CULSE_ERR_PROTO);

#if CULSE_HAVE_SQLITE3
    long pid = (long)getpid();
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_utf8_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    /* What a v0.1.9 hub could have stored: a name and a remark cut in the middle of a character */
    {
        culse_config_t *cfg = calloc(1U, sizeof(*cfg));
        assert(cfg != NULL);
        culse_config_init_defaults(cfg);
        strcpy(cfg->site_title, "Probe \xe4\xb8");
        cfg->node_count = 1U;
        culse_node_cfg_init(&cfg->nodes[0], "old-1");
        strcpy(cfg->nodes[0].name, "old\xe4\xb8");
        strcpy(cfg->nodes[0].public_remark, "\xe4\xb8\xad\xe4");
        seed_db_config(db_path, cfg);
        free(cfg);
    }

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "utf8-admin-pass") == CULSE_OK);
    culse_config_t *hcfg = culse_hub_config(hub);
    assert(strcmp(hcfg->site_title, "Probe ") == 0);
    assert(strcmp(cfg_node(hcfg, "old-1")->name, "old") == 0);
    assert(strcmp(cfg_node(hcfg, "old-1")->public_remark, "\xe4\xb8\xad") == 0);

    /* Emission cleans what is still broken in memory instead of failing the whole document */
    culse_node_cfg_t *mem_node = (culse_node_cfg_t *)cfg_node(hcfg, "old-1");
    strcpy(mem_node->private_remark, "x\xe4\xb8");
    char *pj = culse_proj_state_json(hub, true);
    assert(pj != NULL);
    assert(culse_utf8_valid(pj, strlen(pj)) && strstr(pj, "\"private_remark\":\"x\"") != NULL);
    free(pj);

    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[32768], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"utf8-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* 43 CJK characters (129 bytes) for a 127-byte remark, 22 (66 bytes) for a 63-byte name */
    char remark[160], name[80], body[1024];
    cjk_text(remark, sizeof(remark), 43U);
    cjk_text(name, sizeof(name), 22U);
    (void)snprintf(body, sizeof(body),
                   "{\"id\":\"cjk-1\",\"name\":\"%s\",\"public_remark\":\"%s\",\"private_remark\":\"%s\"}",
                   name, remark, remark);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, body, resp, sizeof(resp), NULL, 0U) == 200);
    char tok[128];
    take_token(resp, tok, sizeof(tok));

    /* 16 CJK characters (48 bytes) for a 47-byte target name */
    char pname[64];
    cjk_text(pname, sizeof(pname), 16U);
    (void)snprintf(body, sizeof(body),
                   "{\"targets\":[{\"id\":1,\"name\":\"%s\",\"host\":\"127.0.0.1\",\"port\":9,\"interval_sec\":60}]}",
                   pname);
    assert(http_call(port, "POST", "/api/admin/pings", sid, body, resp, sizeof(resp), NULL, 0U) == 200);

    /* Input that is not UTF-8 is refused and changes nothing */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"cjk-1\",\"name\":\"bad\xe4\xb8\"}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(strstr(resp, "bad_json") != NULL);

    /* A HELLO with a broken string is a decode error: it is dropped, the node still reports */
    culse_conn_t *ac = open_agent_ws_raw(port, tok);
    memset(&hello, 0, sizeof(hello));
    strcpy(hello.agent_ver, "0.1.9");
    strcpy(hello.os_full, "Debian");
    assert(culse_wire_encode_hello(1U, &hello, frame, sizeof(frame), &flen) == CULSE_OK);
    os = memmem(frame, flen, "Debian", 6U);
    assert(os != NULL);
    os[2] = 0xc0U; /* overlong lead byte */
    ws_send_client_frame(ac, CULSE_WS_OP_BINARY, frame, flen);
    culse_msg_metrics_t m;
    memset(&m, 0, sizeof(m));
    m.cpu_permille = 420U;
    m.mem_total_bytes = 1024ULL * 1024ULL * 1024ULL;
    assert(culse_wire_encode_metrics(2U, &m, frame, sizeof(frame), &flen) == CULSE_OK);
    ws_send_client_frame(ac, CULSE_WS_OP_BINARY, frame, flen);

    bool reported = false;
    for (int i = 0; i < 60 && !reported; i++) {
        int code = http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U);
        assert(code == 200);
        assert(culse_utf8_valid(resp, strlen(resp)));
        reported = strstr(resp, "\"cpu\":42") != NULL;
        if (!reported) sleep_ms(50);
    }
    assert(reported);
    culse_conn_close(ac);

    yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
    assert(doc != NULL);
    yyjson_val *root = yyjson_doc_get_root(doc);
    char want[160];
    cjk_text(want, sizeof(want), 42U);
    assert(strcmp(json_node_str(root, "cjk-1", "public_remark"), want) == 0);
    assert(strcmp(json_node_str(root, "cjk-1", "private_remark"), want) == 0);
    cjk_text(want, sizeof(want), 21U);
    assert(strcmp(json_node_str(root, "cjk-1", "name"), want) == 0);
    assert(json_node_str(root, "cjk-1", "os_full") == NULL);
    yyjson_val *pt = yyjson_arr_get(yyjson_obj_get(root, "ping_targets"), 0U);
    cjk_text(want, sizeof(want), 15U);
    assert(strcmp(yyjson_get_str(yyjson_obj_get(pt, "name")), want) == 0);
    yyjson_doc_free(doc);

    /* Guests get the same valid document */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(culse_utf8_valid(resp, strlen(resp)));

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

/*
 * Traffic quota: the API takes 0..1048576 GiB, and a quota stored by an older hub that would wrap
 * quota << 30 to 0 (any multiple of 2^34) neither divides by zero nor misreads usage.
 */
static void test_quota_bounds(void) {
    /* Percentages are overflow-free for any 64-bit counter */
    assert(culse_pct_u64(0ULL, 0ULL) == 0U);
    assert(culse_pct_u64(UINT64_MAX, UINT64_MAX) == 100U);
    assert(culse_pct_u64(UINT64_MAX / 2ULL, UINT64_MAX) == 50U);
    assert(culse_pct_u64(UINT64_MAX / 4ULL, UINT64_MAX / 2ULL) == 50U);
    assert(culse_pct_u64(1ULL, 3ULL) == 33U);

#if CULSE_HAVE_SQLITE3
    long pid = (long)getpid();
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_quota_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    char tok[128];
    uint8_t hash[CULSE_HASH_BYTES];
    assert(culse_auth_new_node_token(tok, sizeof(tok), hash) == CULSE_OK);
    {
        culse_storage_t *db = NULL;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        culse_node_cfg_t nd;
        culse_node_cfg_init(&nd, "huge-q");
        nd.traffic_quota_gb = 1ULL << 34; /* << 30 wraps to exactly 0 */
        assert(culse_storage_node_save(db, &nd, hash) == CULSE_OK);
        culse_storage_close(db);
    }

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "quota-admin-pass") == CULSE_OK);
    culse_hub_config(hub)->traffic_warn_pct = 1U;
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"quota-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* Two METRICS frames with growing counters run the quota check with the wrapping quota */
    culse_conn_t *ac = open_agent_ws_raw(port, tok);
    uint8_t frame[512];
    size_t flen = 0;
    for (uint32_t i = 0; i < 2U; i++) {
        culse_msg_metrics_t m;
        memset(&m, 0, sizeof(m));
        m.cpu_permille = 130U;
        m.net_rx_total = 1000ULL + (uint64_t)i * (UINT64_MAX / 4ULL);
        m.net_tx_total = 1000ULL;
        m.net_rx_bps = UINT64_MAX;
        assert(culse_wire_encode_metrics(i + 1U, &m, frame, sizeof(frame), &flen) == CULSE_OK);
        ws_send_client_frame(ac, CULSE_WS_OP_BINARY, frame, flen);
    }
    bool reported = false;
    for (int i = 0; i < 60 && !reported; i++) {
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        reported = strstr(resp, "\"cpu\":13") != NULL;
        if (!reported) sleep_ms(50);
    }
    assert(reported);
    assert(strstr(resp, "\"cycle_quota_gb\":17179869184") != NULL);
    culse_conn_close(ac);

    /* The API bound: 0..1048576 GiB, anything else refused and nothing changed */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"huge-q\",\"traffic_quota_gb\":1048577}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(strstr(resp, "invalid_quota") != NULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"huge-q\",\"traffic_quota_gb\":-1}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"huge-q\",\"traffic_quota_gb\":\"5\"}", resp, sizeof(resp), NULL, 0U) == 400);
    assert(cfg_node(culse_hub_config(hub), "huge-q")->traffic_quota_gb == (1ULL << 34));
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"huge-q\",\"traffic_quota_gb\":1048576}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(cfg_node(culse_hub_config(hub), "huge-q")->traffic_quota_gb == 1048576ULL);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"huge-q\",\"traffic_quota_gb\":0}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(cfg_node(culse_hub_config(hub), "huge-q")->traffic_quota_gb == 0ULL);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

/* Sends a request written out in full and returns the status (0 when the hub sent nothing). */
static int raw_request(uint16_t port, const char *text, char *out, size_t cap) {
    culse_conn_t *c = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 3000U, &c) == CULSE_OK);
    assert(culse_conn_write_all(c, (const uint8_t *)text, strlen(text)) == CULSE_OK);
    size_t got = 0;
    while (got + 1U < cap) {
        ssize_t n = culse_conn_read(c, (uint8_t *)out + got, cap - 1U - got);
        if (n <= 0) break;
        got += (size_t)n;
        out[got] = '\0';
        /* A 101 answer keeps the socket open: its head is all there is to read */
        if (strncmp(out, "HTTP/1.1 101 ", 13U) == 0 && strstr(out, "\r\n\r\n") != NULL) break;
    }
    out[got] = '\0';
    culse_conn_close(c);
    culse_http_resp_t hr;
    if (got < 12U || culse_http_parse_response(out, got, &hr) != CULSE_HTTP_OK) return 0;
    return hr.status_code;
}

static int origin_post(uint16_t port, const char *host, const char *origin, char *out, size_t cap) {
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "POST /api/logout HTTP/1.1\r\nHost: %s\r\n%s%s%sContent-Length: 0\r\n"
                     "Connection: close\r\n\r\n",
                     host, origin ? "Origin: " : "", origin ? origin : "", origin ? "\r\n" : "");
    assert(n > 0 && (size_t)n < sizeof(req));
    return raw_request(port, req, out, cap);
}

static int origin_upgrade(uint16_t port, const char *path, const char *origin, const char *extra,
                          char *out, size_t cap) {
    char req[768];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                     "%s%s%s%s\r\n",
                     path, port, origin ? "Origin: " : "", origin ? origin : "", origin ? "\r\n" : "",
                     extra ? extra : "");
    assert(n > 0 && (size_t)n < sizeof(req));
    return raw_request(port, req, out, cap);
}

/* C3: state-changing requests and live sockets opened by a page of another site are refused */
static void test_origin_check(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_origin_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "origin-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char out[8192], host[64], same[96], tok[128];
    (void)snprintf(host, sizeof(host), "127.0.0.1:%u", port);
    (void)snprintf(same, sizeof(same), "http://127.0.0.1:%u", port);

    /* POST: same origin, no Origin, and the forms a proxy or browser may use pass */
    assert(origin_post(port, host, same, out, sizeof(out)) == 200);
    assert(origin_post(port, host, NULL, out, sizeof(out)) == 200);
    assert(origin_post(port, "Probe.Example.com", "https://probe.example.COM", out, sizeof(out)) == 200);
    assert(origin_post(port, "probe.example.com", "https://probe.example.com:8443", out, sizeof(out)) == 200);
    assert(origin_post(port, "probe.example.com:443", "https://probe.example.com", out, sizeof(out)) == 200);
    assert(origin_post(port, "[::1]:8080", "http://[::1]:8080", out, sizeof(out)) == 200);
    /* ...another site, another port, "null" and a non-web scheme do not */
    assert(origin_post(port, host, "http://evil.example", out, sizeof(out)) == 403);
    assert(strstr(out, "\"error\":\"bad_origin\"") != NULL);
    assert(origin_post(port, host, "http://127.0.0.1", out, sizeof(out)) == 403);
    assert(origin_post(port, host, "http://127.0.0.1:1", out, sizeof(out)) == 403);
    assert(origin_post(port, host, "null", out, sizeof(out)) == 403);
    assert(origin_post(port, host, "file://", out, sizeof(out)) == 403);
    assert(origin_post(port, "probe.example.com", "https://probe.example.com.evil.example", out, sizeof(out)) == 403);
    assert(origin_post(port, "probe.example.com:443", "http://probe.example.com", out, sizeof(out)) == 403);

    /* A cross-site login is refused before credentials are even looked at */
    char req[512];
    const char *login_body = "{\"username\":\"admin\",\"password\":\"origin-admin-pass\"}";
    (void)snprintf(req, sizeof(req),
                   "POST /api/login HTTP/1.1\r\nHost: %s\r\nOrigin: http://evil.example\r\n"
                   "Content-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                   host, strlen(login_body), login_body);
    assert(raw_request(port, req, out, sizeof(out)) == 403);
    assert(strstr(out, "Set-Cookie") == NULL);

    /* GET reads are not affected */
    (void)snprintf(req, sizeof(req),
                   "GET /api/state HTTP/1.1\r\nHost: %s\r\nOrigin: http://evil.example\r\nConnection: close\r\n\r\n",
                   host);
    assert(raw_request(port, req, out, sizeof(out)) == 200);

    /* /ws/live: same as POST */
    assert(origin_upgrade(port, "/ws/live", same, NULL, out, sizeof(out)) == 101);
    assert(origin_upgrade(port, "/ws/live", NULL, NULL, out, sizeof(out)) == 101);
    assert(origin_upgrade(port, "/ws/live", "http://evil.example", NULL, out, sizeof(out)) == 403);
    assert(strstr(out, "bad_origin") != NULL);

    /* /ws/agent is not a browser socket: Origin plays no part */
    char resp[4096], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL,
                     "{\"username\":\"admin\",\"password\":\"origin-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"org-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, tok, sizeof(tok));
    char auth_hdr[256];
    (void)snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s\r\n", tok);
    assert(origin_upgrade(port, "/ws/agent", "http://evil.example", auth_hdr, out, sizeof(out)) == 101);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/* C4: a new password takes the current one, checked like a login; the new one then works */
static void test_credential_change(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_cred_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_auth_t *auth = culse_hub_auth(hub);
    auth->argon2_mem_kib = 1024U;
    auth->argon2_passes = 2U;
    assert(culse_auth_set_password(auth, "cred-old-pass") == CULSE_OK);

    /* Unit: same answers as a login, and wrong guesses lock the client out like logins do */
    assert(culse_auth_verify_password(auth, "10.9.0.1", "cred-old-pass") == CULSE_OK);
    assert(culse_auth_verify_password(auth, "10.9.0.1", NULL) == CULSE_ERR_AUTH);
    assert(culse_auth_verify_password(auth, "10.9.0.1", "") == CULSE_ERR_AUTH);
    for (int i = 0; i < 5; i++) {
        assert(culse_auth_verify_password(auth, "10.9.0.2", "guess") == CULSE_ERR_AUTH);
    }
    assert(culse_auth_verify_password(auth, "10.9.0.2", "cred-old-pass") == CULSE_ERR_LIMIT);
    char lsid[CULSE_SID_HEX_LEN + 1U];
    assert(culse_auth_login(auth, "10.9.0.2", "admin", "cred-old-pass", lsid) == CULSE_ERR_LIMIT);

    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[8192], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"cred-old-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/settings", sid, "{\"new_password\":\"cred-new-pass\"}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    assert(strcmp(resp, "{\"error\":\"invalid_current_password\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"new_password\":\"cred-new-pass\",\"current_password\":\"cred-new-pass\"}",
                     resp, sizeof(resp), NULL, 0U) == 403);
    /* Nothing was saved: the old password still signs in */
    char sid2[96];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"cred-old-pass\"}",
                     resp, sizeof(resp), sid2, sizeof(sid2)) == 200);
    assert(http_call(port, "POST", "/api/admin/settings", sid,
                     "{\"new_password\":\"cred-new-pass\",\"current_password\":\"cred-old-pass\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"cred-old-pass\"}",
                     resp, sizeof(resp), sid2, sizeof(sid2)) == 401);
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"cred-new-pass\"}",
                     resp, sizeof(resp), sid2, sizeof(sid2)) == 200);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/*
 * Login throttling: a full limiter table never gives up a counting or locked entry (new clients
 * share a small overflow allowance instead), Argon2 work has a global time budget, and concurrent
 * logins are verified one per event-loop tick without losing any.
 */
static void test_login_throttling(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_thr_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    {
        culse_auth_t *a = calloc(1U, sizeof(*a));
        assert(a != NULL);
        culse_auth_init(a, sec_path);
        a->argon2_mem_kib = 1024U;
        a->argon2_passes = 2U;
        assert(culse_auth_load_or_bootstrap(a, "thr-pass-123", NULL, 0U) == CULSE_OK);
        char sid[CULSE_SID_HEX_LEN + 1U], ip[32];

        /* One locked client and 63 counting ones fill the table */
        for (int i = 0; i < 5; i++) assert(culse_auth_login(a, "198.51.100.1", "admin", "bad", sid) == CULSE_ERR_AUTH);
        for (int i = 0; i < 63; i++) {
            (void)snprintf(ip, sizeof(ip), "198.51.101.%d", i + 1);
            assert(culse_auth_login(a, ip, "admin", "bad", sid) == CULSE_ERR_AUTH);
        }
        /* Rotating keys now draw on the shared allowance (8), then nothing, right password or not */
        for (int i = 0; i < 8; i++) {
            (void)snprintf(ip, sizeof(ip), "198.51.102.%d", i + 1);
            assert(culse_auth_login(a, ip, "admin", "bad", sid) == CULSE_ERR_AUTH);
        }
        uint64_t runs = a->kdf_runs;
        assert(culse_auth_login(a, "198.51.102.200", "admin", "thr-pass-123", sid) == CULSE_ERR_LIMIT);
        assert(culse_auth_verify_password(a, "198.51.102.201", "thr-pass-123") == CULSE_ERR_LIMIT);
        assert(a->kdf_runs == runs); /* refused without spending a verification */
        /* None of it freed the lockout or the strikes */
        assert(culse_auth_login(a, "198.51.100.1", "admin", "thr-pass-123", sid) == CULSE_ERR_LIMIT);
        for (int i = 0; i < 4; i++) assert(culse_auth_login(a, "198.51.101.1", "admin", "bad", sid) == CULSE_ERR_AUTH);
        assert(culse_auth_login(a, "198.51.101.1", "admin", "thr-pass-123", sid) == CULSE_ERR_LIMIT);
        /* The allowance refills with time: one guess per 7.5 s */
        a->overflow_at_ms -= 7500ULL;
        assert(culse_auth_login(a, "198.51.102.202", "admin", "thr-pass-123", sid) == CULSE_OK);
        assert(culse_auth_login(a, "198.51.102.203", "admin", "thr-pass-123", sid) == CULSE_ERR_LIMIT);
        /* A client with a clean record leaves an entry a newcomer may take over */
        assert(culse_auth_login(a, "198.51.101.2", "admin", "thr-pass-123", sid) == CULSE_OK);
        int64_t left = a->overflow_milli;
        assert(culse_auth_login(a, "198.51.103.1", "admin", "thr-pass-123", sid) == CULSE_OK);
        assert(a->overflow_milli == left);

        /* Spent Argon2 budget: refused at once, no verification; time puts it back */
        culse_auth_t *b = calloc(1U, sizeof(*b));
        assert(b != NULL);
        culse_auth_init(b, sec_path);
        assert(culse_auth_load_or_bootstrap(b, NULL, NULL, 0U) == CULSE_OK);
        b->kdf_budget_us = 0;
        b->kdf_at_ms = culse_now_mono_ms() + 1000ULL;
        assert(culse_auth_login(b, "10.8.0.1", "admin", "thr-pass-123", sid) == CULSE_ERR_LIMIT);
        assert(b->kdf_runs == 0U);
        b->kdf_at_ms = culse_now_mono_ms() - 100ULL;
        assert(culse_auth_login(b, "10.8.0.1", "admin", "thr-pass-123", sid) == CULSE_OK);
        assert(b->kdf_runs == 1U && b->kdf_budget_us < 2000000LL);
        free(b);
        free(a);
        (void)unlink(sec_path);
    }

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_auth_t *auth = culse_hub_auth(hub);
    auth->argon2_mem_kib = 1024U;
    auth->argon2_passes = 2U;
    assert(culse_auth_set_password(auth, "thr-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    /* With the budget spent the hub answers 429 rate_limited and verifies nothing */
    auth->kdf_budget_us = -1000000000LL;
    auth->kdf_at_ms = culse_now_mono_ms();
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    char resp[4096];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"thr-admin-pass\"}",
                     resp, sizeof(resp), NULL, 0U) == 429);
    assert(strcmp(resp, "{\"error\":\"rate_limited\"}") == 0);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(auth->kdf_runs == 0U);

    /* Eight logins sent at once all get their answer, verified one per tick */
    auth->kdf_budget_us = 2000000LL;
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    enum { N_LOGIN = 8 };
    culse_conn_t *conns[N_LOGIN];
    const char *lb = "{\"username\":\"admin\",\"password\":\"thr-admin-pass\"}";
    char req[512];
    int rn = snprintf(req, sizeof(req),
                      "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Type: application/json\r\n"
                      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", port, strlen(lb), lb);
    assert(rn > 0 && (size_t)rn < sizeof(req));
    for (int i = 0; i < N_LOGIN; i++) {
        assert(culse_conn_connect("127.0.0.1", port, false, 3000U, &conns[i]) == CULSE_OK);
    }
    for (int i = 0; i < N_LOGIN; i++) {
        assert(culse_conn_write_all(conns[i], (const uint8_t *)req, (size_t)rn) == CULSE_OK);
    }
    for (int i = 0; i < N_LOGIN; i++) {
        char out[2048];
        size_t got = 0;
        while (got + 1U < sizeof(out)) {
            ssize_t n = culse_conn_read(conns[i], (uint8_t *)out + got, sizeof(out) - 1U - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        out[got] = '\0';
        culse_conn_close(conns[i]);
        assert(strncmp(out, "HTTP/1.1 200 ", 13U) == 0 && strstr(out, "culse_sid=") != NULL);
    }
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(auth->kdf_runs == (uint64_t)N_LOGIN);

    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/* Plain blocking TCP client socket */
static int tcp_open(const char *ip, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(port);
    assert(inet_pton(AF_INET, ip, &sin.sin_addr) == 1);
    assert(connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    return fd;
}

static void tcp_send_str(int fd, const char *s) {
    assert(send(fd, s, strlen(s), MSG_NOSIGNAL) == (ssize_t)strlen(s));
}

/* Status of the response head on fd; 0 when the hub closed without one, -1 on timeout. */
static int tcp_read_status(int fd, int timeout_ms) {
    char buf[2048];
    size_t got = 0;
    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, timeout_ms) <= 0) return -1;
        ssize_t n = recv(fd, buf + got, sizeof(buf) - 1U - got, 0);
        if (n <= 0) return got >= 12U ? atoi(buf + 9) : 0;
        got += (size_t)n;
        buf[got] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL || got + 1U >= sizeof(buf)) break;
    }
    return (got >= 12U && strncmp(buf, "HTTP/1.1 ", 9U) == 0) ? atoi(buf + 9) : 0;
}

/* A non-loopback IPv4 address of this machine, so a connection to it has a non-loopback peer */
static bool find_local_ipv4(char *out, size_t cap) {
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0) return false;
    bool found = false;
    for (struct ifaddrs *i = ifs; i != NULL && !found; i = i->ifa_next) {
        if (i->ifa_addr == NULL || i->ifa_addr->sa_family != AF_INET) continue;
        if ((i->ifa_flags & IFF_UP) == 0 || (i->ifa_flags & IFF_LOOPBACK) != 0) continue;
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)i->ifa_addr;
        found = inet_ntop(AF_INET, &s4->sin_addr, out, (socklen_t)cap) != NULL;
    }
    freeifaddrs(ifs);
    return found;
}

static int live_upgrade(uint16_t port, const char *xff) {
    int fd = tcp_open("127.0.0.1", port);
    char req[512];
    (void)snprintf(req, sizeof(req),
                   "GET /ws/live HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                   "X-Forwarded-For: %s\r\n\r\n", port, xff);
    tcp_send_str(fd, req);
    return fd;
}

/*
 * Connection slots: a request must be complete within a total deadline however slowly it trickles
 * in, a reserve of slots stays open for agents when the rest are taken, one peer cannot hold more
 * than its share, and anonymous live sockets are capped per visitor address.
 */
static void test_connection_budget(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_slots_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    /* Both ends of every socket live in this process */
    struct rlimit rl;
    assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
    if (rl.rlim_cur < 2048U && rl.rlim_max > rl.rlim_cur) {
        rl.rlim_cur = rl.rlim_max < 2048U ? rl.rlim_max : 2048U;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "slots-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[8192], sid[96], tok[128];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"slots-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"slot-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, tok, sizeof(tok));

    /* 1. A head trickled in a line every 500 ms is cut off at the 10 s deadline */
    {
        int fd = tcp_open("127.0.0.1", port);
        tcp_send_str(fd, "GET /api/state HTTP/1.1\r\n");
        uint64_t t0 = culse_now_mono_ms();
        bool closed = false;
        while (!closed && culse_now_mono_ms() - t0 < 14000ULL) {
            sleep_ms(500);
            char b[64];
            ssize_t n = recv(fd, b, sizeof(b), MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) ||
                send(fd, "X-Pad: 1\r\n", 10U, MSG_NOSIGNAL) < 0) {
                closed = true;
            }
        }
        uint64_t took = culse_now_mono_ms() - t0;
        close(fd);
        assert(closed && took >= 9500ULL && took < 12000ULL);
    }

    /* 2. Anonymous live sockets: 8 per visitor address, others unaffected */
    {
        enum { LIVE_N = 8 };
        int lfd[LIVE_N];
        for (int i = 0; i < LIVE_N; i++) {
            lfd[i] = live_upgrade(port, "198.51.100.7");
            assert(tcp_read_status(lfd[i], 3000) == 101);
        }
        int extra = live_upgrade(port, "203.0.113.5, 198.51.100.7");
        assert(tcp_read_status(extra, 3000) == 429);
        close(extra);
        int other = live_upgrade(port, "198.51.100.8");
        assert(tcp_read_status(other, 3000) == 101);
        close(other);
        for (int i = 0; i < LIVE_N; i++) close(lfd[i]);
    }

    /* 3. With all but the reserve taken, a newcomer must be an agent */
    {
        enum { GENERAL = (int)(CULSE_MAX_CONNS - 64U) };
        int *idle = calloc((size_t)GENERAL, sizeof(int));
        assert(idle != NULL);
        for (int i = 0; i < GENERAL; i++) idle[i] = tcp_open("127.0.0.1", port);
        sleep_ms(500);
        int web = tcp_open("127.0.0.1", port);
        tcp_send_str(web, "GET /api/state HTTP/1.1\r\nHost: x\r\n\r\n");
        assert(tcp_read_status(web, 3000) == 503);
        close(web);
        culse_conn_t *ac = open_agent_ws_raw(port, tok); /* asserts 101 */
        culse_conn_close(ac);
        for (int i = 0; i < GENERAL; i++) close(idle[i]);
        free(idle);
    }

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    unlink_db(db_path);

    /*
     * 4. One peer address holds at most 32 non-agent connections. Loopback (a local proxy) is
     *    exempt, so this needs a hub on an address of this machine that is not loopback.
     */
    char local_ip[INET_ADDRSTRLEN];
    if (find_local_ipv4(local_ip, sizeof(local_ip))) {
        assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
        assert(culse_hub_listen(hub, local_ip, 0U) == CULSE_OK);
        port = culse_hub_port(hub);
        hctx.hub = hub;
        hctx.stop = 0;
        assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
        int pfd[32];
        for (int i = 0; i < 32; i++) pfd[i] = tcp_open(local_ip, port);
        sleep_ms(300);
        int over = tcp_open(local_ip, port);
        tcp_send_str(over, "GET /api/state HTTP/1.1\r\nHost: x\r\n\r\n");
        assert(tcp_read_status(over, 3000) == 0); /* closed at accept, no answer */
        close(over);
        close(pfd[0]);
        sleep_ms(300);
        int again = tcp_open(local_ip, port);
        tcp_send_str(again, "GET /api/state HTTP/1.1\r\nHost: x\r\n\r\n");
        assert(tcp_read_status(again, 3000) == 200);
        close(again);
        for (int i = 1; i < 32; i++) close(pfd[i]);
        hctx.stop = 1;
        (void)pthread_join(hth, NULL);
        culse_hub_destroy(hub);
    } else {
        printf("test_connection_budget: no non-loopback IPv4 address, per-peer cap not exercised\n");
    }

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/*
 * A history flush that keeps failing backs off (1, 2, 4 ... 60 s) instead of being retried on
 * every agent frame that finds the buffer past its high-water mark.
 */
static void test_flush_backoff(void) {
#if CULSE_HAVE_SQLITE3
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    long pid = (long)getpid();
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_flush_%ld", pid);
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    char tok[128];
    uint8_t hash[CULSE_HASH_BYTES];
    assert(culse_auth_new_node_token(tok, sizeof(tok), hash) == CULSE_OK);
    {
        culse_config_t *cfg = calloc(1U, sizeof(*cfg));
        assert(cfg != NULL);
        culse_config_init_defaults(cfg);
        cfg->ping_count = CULSE_MAX_PING_TARGETS;
        for (uint16_t i = 0; i < CULSE_MAX_PING_TARGETS; i++) {
            culse_ping_cfg_t *p = &cfg->pings[i];
            p->id = (uint16_t)(i + 1U);
            (void)snprintf(p->name, sizeof(p->name), "t%u", (unsigned)i + 1U);
            strcpy(p->host, "127.0.0.1");
            p->port = 9U;
            p->interval_sec = 3600U;
            p->enabled = true;
        }
        seed_db_config(db_path, cfg);
        culse_storage_t *db = NULL;
        assert(culse_storage_open(db_path, &db) == CULSE_OK);
        culse_node_cfg_t nd;
        culse_node_cfg_init(&nd, "flush-1");
        assert(culse_storage_node_save(db, &nd, hash) == CULSE_OK);
        culse_storage_close(db);
        free(cfg);
    }

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "flush-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);

    /* Every write into ping_1m now fails at once, as a broken or full database would */
    sqlite3 *side = NULL;
    assert(sqlite3_open(db_path, &side) == SQLITE_OK);
    assert(sqlite3_exec(side, "CREATE TRIGGER fail_pings BEFORE INSERT ON ping_1m "
                              "BEGIN SELECT RAISE(ABORT, 'test: disk trouble'); END;",
                        NULL, NULL, NULL) == SQLITE_OK);

    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    char resp[16384], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"flush-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);

    /* 200 frames of 8 results: past 80 % of the buffer from frame 103 on */
    culse_conn_t *ac = open_agent_ws_raw(port, tok);
    uint8_t frame[512];
    size_t flen = 0;
    for (uint32_t f = 0; f < 200U; f++) {
        culse_msg_ping_result_t pr;
        memset(&pr, 0, sizeof(pr));
        pr.count = CULSE_MAX_PING_TARGETS;
        for (uint8_t i = 0; i < CULSE_MAX_PING_TARGETS; i++) {
            pr.items[i].target_id = (uint16_t)(i + 1U);
            pr.items[i].rtt_us = 1000U + f;
            pr.items[i].ok = 1U;
        }
        assert(culse_wire_encode_ping_result(f + 1U, &pr, frame, sizeof(frame), &flen) == CULSE_OK);
        ws_send_client_frame(ac, CULSE_WS_OP_BINARY, frame, flen);
    }
    /* A METRICS frame after them: once it shows, every frame before it has been handled */
    culse_msg_metrics_t m;
    memset(&m, 0, sizeof(m));
    m.cpu_permille = 770U;
    assert(culse_wire_encode_metrics(999U, &m, frame, sizeof(frame), &flen) == CULSE_OK);
    ws_send_client_frame(ac, CULSE_WS_OP_BINARY, frame, flen);
    bool seen = false;
    for (int i = 0; i < 100 && !seen; i++) {
        assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
        seen = strstr(resp, "\"cpu\":77") != NULL;
        if (!seen) sleep_ms(20);
    }
    assert(seen);
    culse_conn_close(ac);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    /* ~98 frames found the buffer full; only the first (and a retry if a second went by) tried */
    uint32_t tries = culse_hub_flush_failures(hub);
    assert(tries >= 1U && tries <= 3U);

    /* Once the database takes writes again, the next flush goes through and the count resets */
    assert(sqlite3_exec(side, "DROP TRIGGER fail_pings;", NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_close(side);
    assert(culse_hub_flush_now(hub) == CULSE_OK);
    assert(culse_hub_flush_failures(hub) == 0U);

    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

/* GET /api/agent/ip with a bearer token: 200 while the token is valid, 401 once it is not. */
static int agent_ip_status(uint16_t port, const char *token) {
    char hdr[256];
    uint8_t buf[2048];
    size_t blen = 0;
    (void)snprintf(hdr, sizeof(hdr), "Authorization: Bearer %s\r\n", token);
    return http_call_raw(port, "GET", "/api/agent/ip", hdr, NULL, buf, sizeof(buf), &blen);
}

/*
 * POST /api/admin/nodes/<id>/token: a node whose token leaked gets a new one without losing its
 * settings or history. The old token stops working at once, the agent connected with it is dropped,
 * and a restart keeps the new token and not the old one.
 */
static void test_token_reissue(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_reissue_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "reissue-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96], old_tok[128], new_tok[128];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"reissue-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"leak-1\",\"name\":\"Leaky\",\"public_remark\":\"kept\"}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, old_tok, sizeof(old_tok));
    culse_conn_t *ws = open_agent_ws_raw(port, old_tok);
    wait_node_online_state(port, sid, "leak-1", true);
    assert(agent_ip_status(port, old_tok) == 200);

    /* Unknown node, signed out: refused, nothing changes */
    assert(http_call(port, "POST", "/api/admin/nodes/nope-1/token", sid, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(strcmp(resp, "{\"error\":\"invalid_node\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/nodes/leak-1/token", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 401);
    assert(agent_ip_status(port, old_tok) == 200);

    assert(http_call(port, "POST", "/api/admin/nodes/leak-1/token", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strncmp(resp, "{\"ok\":true,\"token\":\"", 20U) == 0);
    take_token(resp, new_tok, sizeof(new_tok));
    assert(strcmp(new_tok, old_tok) != 0);

    /* The agent on the old token is dropped and cannot come back with it */
    wait_node_online_state(port, sid, "leak-1", false);
    culse_conn_close(ws);
    assert(agent_ip_status(port, old_tok) == 401);
    assert(agent_ip_status(port, new_tok) == 200);
    ws = open_agent_ws_raw(port, new_tok);
    wait_node_online_state(port, sid, "leak-1", true);
    culse_conn_close(ws);

    /* The node itself is unchanged */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"name\":\"Leaky\"") != NULL && strstr(resp, "\"public_remark\":\"kept\"") != NULL);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);

#if CULSE_HAVE_SQLITE3
    /* A restart reads the new hash from the database */
    char nid[32];
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    assert(culse_auth_verify_node_token(culse_hub_auth(hub), new_tok, nid, sizeof(nid)) && strcmp(nid, "leak-1") == 0);
    assert(!culse_auth_verify_node_token(culse_hub_auth(hub), old_tok, nid, sizeof(nid)));
    culse_hub_destroy(hub);
#endif

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/*
 * A loopback stand-in for the Telegram Bot API and a webhook receiver at once: requests whose path
 * starts with /bot are Telegram's, the rest the webhook's. Each side answers with the status set for
 * it; while `hold` is set a request is kept waiting before it is answered.
 */
typedef struct {
    int                   lfd;
    uint16_t              port;
    volatile sig_atomic_t stop;
    pthread_mutex_t       mu;
    int                   tg_status, wh_status;
    unsigned              wh_fail_left; /* webhook requests still to answer 500, before wh_status */
    bool                  hold;
    unsigned              tg_count, wh_count;
    char                  tg_path[256];
    char                  wh_body[1024];
} alert_srv_t;

static void *alert_srv_thread(void *arg) {
    alert_srv_t *s = (alert_srv_t *)arg;
    while (!s->stop) {
        struct pollfd pfd = { .fd = s->lfd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 20) <= 0) continue;
        int fd = accept(s->lfd, NULL, NULL);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        char req[4096];
        size_t got = 0, want = 0;
        while (got + 1U < sizeof(req)) {
            ssize_t n = recv(fd, req + got, sizeof(req) - 1U - got, 0);
            if (n <= 0) break;
            got += (size_t)n;
            req[got] = '\0';
            char *hend = strstr(req, "\r\n\r\n");
            if (want == 0U && hend != NULL) {
                const char *cl = strstr(req, "Content-Length:");
                want = (size_t)(hend - req) + 4U + ((cl != NULL && cl < hend) ? (size_t)strtoul(cl + 15, NULL, 10) : 0U);
            }
            if (want > 0U && got >= want) break;
        }
        req[got] = '\0';
        char path[256] = "";
        (void)sscanf(req, "POST %255s ", path);
        bool tg = strncmp(path, "/bot", 4U) == 0;
        for (;;) {
            pthread_mutex_lock(&s->mu);
            bool hold = s->hold && !s->stop;
            pthread_mutex_unlock(&s->mu);
            if (!hold) break;
            sleep_ms(5);
        }
        pthread_mutex_lock(&s->mu);
        int status;
        if (tg) {
            s->tg_count++;
            (void)snprintf(s->tg_path, sizeof(s->tg_path), "%s", path);
            status = s->tg_status;
        } else {
            s->wh_count++;
            const char *b = strstr(req, "\r\n\r\n");
            (void)snprintf(s->wh_body, sizeof(s->wh_body), "%s", b ? b + 4 : "");
            if (s->wh_fail_left > 0U) {
                s->wh_fail_left--;
                status = 500;
            } else {
                status = s->wh_status;
            }
        }
        pthread_mutex_unlock(&s->mu);
        char resp[128];
        int rn = snprintf(resp, sizeof(resp), "HTTP/1.1 %d X\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", status);
        srv_send(fd, resp, (size_t)rn);
        close(fd);
    }
    return NULL;
}

static void alert_srv_start(alert_srv_t *s, pthread_t *th) {
    memset(s, 0, sizeof(*s));
    assert(pthread_mutex_init(&s->mu, NULL) == 0);
    s->tg_status = 200;
    s->wh_status = 200;
    s->lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(s->lfd >= 0);
    int one = 1;
    (void)setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s->lfd, (struct sockaddr *)&a, sizeof(a)) == 0);
    assert(listen(s->lfd, 128) == 0);
    socklen_t alen = sizeof(a);
    assert(getsockname(s->lfd, (struct sockaddr *)&a, &alen) == 0);
    s->port = ntohs(a.sin_port);
    assert(pthread_create(th, NULL, alert_srv_thread, s) == 0);
}

static void alert_srv_stop(alert_srv_t *s, pthread_t th) {
    s->stop = 1;
    (void)pthread_join(th, NULL);
    close(s->lfd);
    pthread_mutex_destroy(&s->mu);
}

static void alert_srv_set(alert_srv_t *s, int tg_status, int wh_status, bool hold) {
    pthread_mutex_lock(&s->mu);
    s->tg_status = tg_status;
    s->wh_status = wh_status;
    s->hold = hold;
    pthread_mutex_unlock(&s->mu);
}

static void alert_srv_counts(alert_srv_t *s, unsigned *tg, unsigned *wh) {
    pthread_mutex_lock(&s->mu);
    if (tg) *tg = s->tg_count;
    if (wh) *wh = s->wh_count;
    pthread_mutex_unlock(&s->mu);
}

/* site.alert_test as the admin sees it */
static void read_alert_test(uint16_t port, const char *sid, char *state, size_t scap, char *err, size_t ecap) {
    static char resp[65536];
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    yyjson_doc *doc = yyjson_read(resp, strlen(resp), 0);
    assert(doc != NULL);
    yyjson_val *at = yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "site"), "alert_test");
    assert(yyjson_is_obj(at) && yyjson_obj_size(at) == 2U);
    (void)snprintf(state, scap, "%s", yyjson_get_str(yyjson_obj_get(at, "state")));
    (void)snprintf(err, ecap, "%s", yyjson_get_str(yyjson_obj_get(at, "error")));
    yyjson_doc_free(doc);
}

/* Starts a test message and waits for its outcome; returns the error code ("" for ok) */
static void run_alert_test(uint16_t port, const char *sid, const char *body, char *err, size_t ecap) {
    char resp[1024], state[16];
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, body, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strcmp(resp, "{\"ok\":true}") == 0);
    for (int i = 0; i < 400; i++) {
        read_alert_test(port, sid, state, sizeof(state), err, ecap);
        if (strcmp(state, "running") != 0) break;
        sleep_ms(10);
    }
    assert(strcmp(state, err[0] ? "error" : "ok") == 0);
}

/*
 * POST /api/admin/alerts/test reports what really happened: the body's channels override the saved
 * ones without being saved, each channel's failure has its own code, both channels must succeed,
 * and a second test while one runs is refused.
 */
static void test_alert_test_outcome(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_atest_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    alert_srv_t srv;
    pthread_t sth;
    alert_srv_start(&srv, &sth);
    char tg_api[64];
    (void)snprintf(tg_api, sizeof(tg_api), "http://127.0.0.1:%u", srv.port);
    culse_alert_set_telegram_api(tg_api);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "atest-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96], state[16], err[64], body[512];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"atest-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    read_alert_test(port, sid, state, sizeof(state), err, sizeof(err));
    assert(strcmp(state, "idle") == 0 && err[0] == '\0');

    /* Nothing configured, saved or sent; a body that is not an object */
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, NULL, resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"no_channel\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, "{\"telegram_bot_token\":\"1:x\",\"webhook_url\":\"\"}",
                     resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"no_channel\"}") == 0);
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, "[1]", resp, sizeof(resp), NULL, 0U) == 400);
    assert(strcmp(resp, "{\"error\":\"bad_json\"}") == 0);
    read_alert_test(port, sid, state, sizeof(state), err, sizeof(err));
    assert(strcmp(state, "idle") == 0);

    /* An unsaved webhook from the form: delivered, reported ok, and still not saved */
    (void)snprintf(body, sizeof(body), "{\"webhook_url\":\"http://127.0.0.1:%u/hook\"}", srv.port);
    run_alert_test(port, sid, body, err, sizeof(err));
    assert(err[0] == '\0');
    unsigned tg = 0, wh = 0;
    alert_srv_counts(&srv, &tg, &wh);
    assert(tg == 0U && wh == 1U);
    pthread_mutex_lock(&srv.mu);
    assert(strstr(srv.wh_body, "\"event\":\"test\"") != NULL);
    pthread_mutex_unlock(&srv.mu);
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"webhook_url\":\"\"") != NULL);

    /* An answer outside 2xx, and no answer at all */
    alert_srv_set(&srv, 200, 503, false);
    run_alert_test(port, sid, body, err, sizeof(err));
    assert(strcmp(err, "webhook_http_503") == 0);
    char closed[256];
    (void)snprintf(closed, sizeof(closed), "{\"webhook_url\":\"http://127.0.0.1:%u/hook\"}", pick_closed_loopback_port());
    run_alert_test(port, sid, closed, err, sizeof(err));
    assert(strcmp(err, "webhook_failed") == 0);

    /* Both channels: both must succeed, Telegram's failure is reported first, and both are tried */
    (void)snprintf(body, sizeof(body), "{\"telegram_bot_token\":\"123:abc\",\"telegram_chat_id\":\"42\","
                                       "\"webhook_url\":\"http://127.0.0.1:%u/hook\"}", srv.port);
    alert_srv_set(&srv, 401, 500, false);
    alert_srv_counts(&srv, &tg, &wh);
    run_alert_test(port, sid, body, err, sizeof(err));
    assert(strcmp(err, "telegram_http_401") == 0);
    unsigned tg2 = 0, wh2 = 0;
    alert_srv_counts(&srv, &tg2, &wh2);
    assert(tg2 == tg + 1U && wh2 == wh + 1U);
    alert_srv_set(&srv, 200, 500, false);
    run_alert_test(port, sid, body, err, sizeof(err));
    assert(strcmp(err, "webhook_http_500") == 0);
    alert_srv_set(&srv, 200, 200, false);
    run_alert_test(port, sid, body, err, sizeof(err));
    assert(err[0] == '\0');
    pthread_mutex_lock(&srv.mu);
    assert(strcmp(srv.tg_path, "/bot123:abc/sendMessage") == 0);
    pthread_mutex_unlock(&srv.mu);

    /* One test at a time: the second is refused while the first waits for its answer */
    alert_srv_set(&srv, 200, 200, true);
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, body, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/alerts/test", sid, body, resp, sizeof(resp), NULL, 0U) == 409);
    assert(strcmp(resp, "{\"error\":\"test_running\"}") == 0);
    read_alert_test(port, sid, state, sizeof(state), err, sizeof(err));
    assert(strcmp(state, "running") == 0 && err[0] == '\0');
    alert_srv_set(&srv, 200, 200, false);
    for (int i = 0; i < 400 && strcmp(state, "running") == 0; i++) {
        sleep_ms(10);
        read_alert_test(port, sid, state, sizeof(state), err, sizeof(err));
    }
    assert(strcmp(state, "ok") == 0);

    /* Saved channels are used when the body leaves a field out or empty */
    (void)snprintf(body, sizeof(body), "{\"webhook_url\":\"http://127.0.0.1:%u/saved\"}", srv.port);
    assert(http_call(port, "POST", "/api/admin/settings", sid, body, resp, sizeof(resp), NULL, 0U) == 200);
    alert_srv_set(&srv, 200, 418, false);
    run_alert_test(port, sid, "{\"webhook_url\":\"\",\"telegram_bot_token\":\"\"}", err, sizeof(err));
    assert(strcmp(err, "webhook_http_418") == 0);
    alert_srv_set(&srv, 200, 200, false);
    run_alert_test(port, sid, NULL, err, sizeof(err));
    assert(err[0] == '\0');

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    alert_srv_stop(&srv, sth);
    culse_alert_set_telegram_api(NULL);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

static void wait_srv_counts(alert_srv_t *s, unsigned tg_want, unsigned wh_want, int timeout_ms) {
    unsigned tg = 0, wh = 0;
    for (int waited = 0; waited <= timeout_ms; waited += 10) {
        alert_srv_counts(s, &tg, &wh);
        if (tg >= tg_want && wh >= wh_want) return;
        sleep_ms(10);
    }
    fprintf(stderr, "alert server saw tg=%u wh=%u, wanted %u/%u\n", tg, wh, tg_want, wh_want);
    assert(0 && "alerts not delivered in time");
}

/*
 * Alert delivery: a bounded queue that refuses (never drops) once full, a failed channel retried
 * without sending the others twice, and a node marked alerted only once its alert was taken.
 */
static void test_alert_queue_and_retry(void) {
    alert_srv_t srv;
    pthread_t sth;
    alert_srv_start(&srv, &sth);
    char tg_api[64];
    (void)snprintf(tg_api, sizeof(tg_api), "http://127.0.0.1:%u", srv.port);
    culse_alert_set_telegram_api(tg_api);
    culse_alert_cfg_t ac;
    memset(&ac, 0, sizeof(ac));
    (void)snprintf(ac.webhook_url, sizeof(ac.webhook_url), "http://127.0.0.1:%u/hook", srv.port);

    /* 1. While the receiver stalls, the queue takes exactly its capacity and refuses the next one */
    alert_srv_set(&srv, 200, 200, true);
    unsigned taken = 0;
    while (culse_alert_dispatch_async(&ac, "queue", "q-0", "[culse] queued")) {
        taken++;
        assert(taken <= CULSE_ALERT_QUEUE_CAP);
    }
    assert(taken == CULSE_ALERT_QUEUE_CAP);

    /* 2. A node due for its offline alert stays due while the queue is full, and is alerted after */
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_aq_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_config_t *cfg = culse_hub_config(hub);
    cfg->offline_grace_sec = 1U;
    culse_strlcpy(cfg->webhook_url, sizeof(cfg->webhook_url), ac.webhook_url);
    cfg->node_count = 1U;
    culse_node_cfg_init(&cfg->nodes[0], "q-1");
    culse_node_live_t *lv = culse_hub_find_live(hub, "q-1", true);
    assert(lv != NULL);
    lv->presence = CULSE_NODE_OFFLINE_GRACE;
    lv->offline_since_ms = culse_now_mono_ms() - 5000ULL;
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    sleep_ms(500);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_OFFLINE_GRACE);

    alert_srv_set(&srv, 200, 200, false);
    wait_srv_counts(&srv, 0U, taken, 4000);
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    wait_srv_counts(&srv, 0U, taken + 1U, 4000);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(lv->presence == CULSE_NODE_OFFLINE_ALERTED);
    pthread_mutex_lock(&srv.mu);
    assert(strstr(srv.wh_body, "\"event\":\"node_offline\"") != NULL && strstr(srv.wh_body, "\"node_id\":\"q-1\"") != NULL);
    pthread_mutex_unlock(&srv.mu);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);

    /* 3. A webhook that fails once is sent again (after 5 s); Telegram, which took it, is not */
    unsigned tg0 = 0, wh0 = 0;
    alert_srv_counts(&srv, &tg0, &wh0);
    pthread_mutex_lock(&srv.mu);
    srv.wh_fail_left = 1U;
    pthread_mutex_unlock(&srv.mu);
    culse_strlcpy(ac.tg_bot_token, sizeof(ac.tg_bot_token), "77:retry");
    culse_strlcpy(ac.tg_chat_id, sizeof(ac.tg_chat_id), "9");
    assert(culse_alert_dispatch_async(&ac, "retry", "r-1", "[culse] retried"));
    wait_srv_counts(&srv, tg0 + 1U, wh0 + 1U, 3000);
    wait_srv_counts(&srv, tg0 + 1U, wh0 + 2U, 9000);
    sleep_ms(200);
    unsigned tg1 = 0, wh1 = 0;
    alert_srv_counts(&srv, &tg1, &wh1);
    assert(tg1 == tg0 + 1U && wh1 == wh0 + 2U);
    pthread_mutex_lock(&srv.mu);
    assert(strstr(srv.wh_body, "\"event\":\"retry\"") != NULL);
    pthread_mutex_unlock(&srv.mu);

    /* Nowhere to send it: nothing to hold back */
    culse_alert_cfg_t none;
    memset(&none, 0, sizeof(none));
    assert(culse_alert_dispatch_async(&none, "none", "n-1", "[culse] nowhere"));

    alert_srv_stop(&srv, sth);
    culse_alert_set_telegram_api(NULL);
}

/* `key` of node `node_id` in a /api/state document as an integer; false when the node or key is absent */
static bool state_node_int(const char *json, const char *node_id, const char *key, int64_t *out) {
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    assert(doc != NULL);
    bool found = false;
    size_t idx, max;
    yyjson_val *nv;
    yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(doc), "nodes"), idx, max, nv) {
        const char *id = yyjson_get_str(yyjson_obj_get(nv, "id"));
        yyjson_val *v = yyjson_obj_get(nv, key);
        if (id != NULL && strcmp(id, node_id) == 0 && yyjson_is_int(v)) {
            *out = yyjson_get_sint(v);
            found = true;
        }
    }
    yyjson_doc_free(doc);
    return found;
}

/*
 * A guest sees when an offline node last reported; the time is stored when its agent leaves and kept
 * over a restart, after which a node seen before is in its offline grace (and alerts if its agent does
 * not come back) while a node never seen stays NEVER_SEEN.
 */
static void test_last_seen_and_start_grace(void) {
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_seen_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "seen-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96], tok[128];
    int64_t ls = 0;
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"seen-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"idle-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"seen-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    take_token(resp, tok, sizeof(tok));

    int64_t t0 = culse_now_utc_sec();
    culse_conn_t *ws = open_agent_ws_raw(port, tok);
    wait_node_online_state(port, sid, "seen-1", true);
    /* Online, or never heard from: no time to show */
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(!state_node_int(resp, "seen-1", "last_seen", &ls) && !state_node_int(resp, "idle-1", "last_seen", &ls));

    /* An agent that closes the WebSocket properly has gone offline, before its socket is shut */
    ws_send_client_frame(ws, CULSE_WS_OP_CLOSE, NULL, 0U);
    wait_node_online_state(port, sid, "seen-1", false);
    culse_conn_close(ws);
    int64_t t1 = culse_now_utc_sec();
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(state_node_int(resp, "seen-1", "last_seen", &ls) && ls >= t0 && ls <= t1);
    int64_t none = 0;
    assert(!state_node_int(resp, "idle-1", "last_seen", &none));
#if CULSE_HAVE_SQLITE3
    /* Written when the agent left, without waiting for the next flush */
    assert(raw_int(db_path, "SELECT last_seen FROM nodes WHERE id='seen-1';") == ls);
    assert(raw_int(db_path, "SELECT last_seen FROM nodes WHERE id='idle-1';") == 0);
#endif
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);

#if CULSE_HAVE_SQLITE3
    /* After a restart the time is still known */
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    char *guest = culse_proj_state_json(hub, false);
    assert(guest != NULL);
    int64_t ls2 = 0;
    assert(state_node_int(guest, "seen-1", "last_seen", &ls2) && ls2 == ls);
    assert(!state_node_int(guest, "idle-1", "last_seen", &ls2));
    free(guest);

    /*
     * A node seen before starts in its offline grace, with the start allowance on top; one never seen
     * stays NEVER_SEEN. Not reconnecting in time is reported, like a node lost while the hub ran.
     */
    culse_node_live_t *seen = culse_hub_find_live(hub, "seen-1", false);
    culse_node_live_t *idle = culse_hub_find_live(hub, "idle-1", false);
    assert(seen != NULL && idle != NULL);
    assert(seen->presence == CULSE_NODE_OFFLINE_GRACE && seen->grace_extra_ms == CULSE_START_GRACE_EXTRA_MS);
    assert(idle->presence == CULSE_NODE_NEVER_SEEN && idle->offline_since_ms == 0ULL);

    alert_srv_t srv;
    pthread_t sth;
    alert_srv_start(&srv, &sth);
    culse_config_t *cfg = culse_hub_config(hub);
    cfg->offline_grace_sec = 1U;
    (void)snprintf(cfg->webhook_url, sizeof(cfg->webhook_url), "http://127.0.0.1:%u/hook", srv.port);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    hctx.hub = hub;
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    sleep_ms(1500); /* past offline_grace_sec, within the start allowance */
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    unsigned tg = 0, wh = 0;
    alert_srv_counts(&srv, &tg, &wh);
    assert(wh == 0U && seen->presence == CULSE_NODE_OFFLINE_GRACE);

    seen->offline_since_ms -= (uint64_t)CULSE_START_GRACE_EXTRA_MS; /* the allowance has run out */
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    wait_srv_counts(&srv, 0U, 1U, 4000);
    sleep_ms(300);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(seen->presence == CULSE_NODE_OFFLINE_ALERTED && idle->presence == CULSE_NODE_NEVER_SEEN);
    alert_srv_counts(&srv, &tg, &wh);
    assert(wh == 1U);
    pthread_mutex_lock(&srv.mu);
    assert(strstr(srv.wh_body, "\"event\":\"node_offline\"") != NULL && strstr(srv.wh_body, "\"node_id\":\"seen-1\"") != NULL);
    pthread_mutex_unlock(&srv.mu);
    culse_hub_destroy(hub);

    /* An agent that reconnects within the allowance ends the grace without an alert */
    hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    cfg = culse_hub_config(hub);
    cfg->offline_grace_sec = 1U;
    (void)snprintf(cfg->webhook_url, sizeof(cfg->webhook_url), "http://127.0.0.1:%u/hook", srv.port);
    seen = culse_hub_find_live(hub, "seen-1", false);
    assert(seen != NULL && seen->presence == CULSE_NODE_OFFLINE_GRACE);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    port = culse_hub_port(hub);
    hctx.hub = hub;
    hctx.stop = 0;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
    ws = open_agent_ws_raw(port, tok);
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"seen-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    wait_node_online_state(port, sid, "seen-1", true);
    seen->offline_since_ms -= (uint64_t)CULSE_START_GRACE_EXTRA_MS; /* harmless now: the node is online */
    sleep_ms(1500);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    assert(seen->presence == CULSE_NODE_ONLINE && seen->grace_extra_ms == 0U);
    alert_srv_counts(&srv, &tg, &wh);
    assert(wh == 1U);
    culse_conn_close(ws);
    culse_hub_destroy(hub);
    alert_srv_stop(&srv, sth);
#endif

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
}

/* History: a ping bucket in which no probe answered has no latency, only loss 100 */
static void test_history_lost_buckets(void) {
#if CULSE_HAVE_SQLITE3
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_lost_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_config_t *cfg = culse_hub_config(hub);
    cfg->node_count = 1U;
    culse_node_cfg_init(&cfg->nodes[0], "lost-1");

    /* Minute A: one answer, one loss. Minute B: only losses */
    const int64_t a = (culse_now_utc_sec() / 60 - 10) * 60, b = a + 60;
    culse_ping_row_t p[4];
    memset(p, 0, sizeof(p));
    for (size_t i = 0; i < 4U; i++) {
        strcpy(p[i].node_id, "lost-1");
        p[i].target_id = 2U;
        p[i].ts = (i < 2U ? a : b) + 1 + (int64_t)i;
    }
    p[0].ok = 1U; p[0].rtt_us = 12000U;
    assert(culse_storage_flush_batch(culse_hub_storage(hub), NULL, 0U, p, 4U, NULL, 0U) == CULSE_OK);

    culse_err_t err = CULSE_ERR_INVAL;
    char *json = culse_proj_history_json(hub, "lost-1", "1h", false, &err);
    assert(json != NULL && err == CULSE_OK);
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    assert(doc != NULL);
    yyjson_val *pings = yyjson_obj_get(yyjson_doc_get_root(doc), "pings");
    assert(yyjson_arr_size(pings) == 2U);
    yyjson_val *pa = yyjson_arr_get(pings, 0), *pb = yyjson_arr_get(pings, 1);
    assert(yyjson_get_sint(yyjson_obj_get(pa, "ts")) == a && yyjson_get_num(yyjson_obj_get(pa, "loss")) == 50.0);
    assert(yyjson_get_num(yyjson_obj_get(pa, "rtt_ms")) == 12.0);
    assert(yyjson_obj_get(pa, "rtt_min") != NULL && yyjson_obj_get(pa, "rtt_max") != NULL);
    assert(yyjson_get_sint(yyjson_obj_get(pb, "ts")) == b && yyjson_obj_size(pb) == 3U);
    assert(yyjson_get_num(yyjson_obj_get(pb, "loss")) == 100.0 && yyjson_get_uint(yyjson_obj_get(pb, "target_id")) == 2U);
    assert(yyjson_obj_get(pb, "rtt_ms") == NULL && yyjson_obj_get(pb, "rtt_min") == NULL && yyjson_obj_get(pb, "rtt_max") == NULL);
    yyjson_doc_free(doc);
    free(json);

    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

/* A restarted hub runs an overdue rollup at once and leaves a recent one alone until its hour is up */
static void test_rollup_after_restart(void) {
#if CULSE_HAVE_SQLITE3
    char dir[128], ini_path[160], sec_path[160], db_path[160], sql[256];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_rstart_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);

    for (int overdue = 1; overdue >= 0; overdue--) {
        const int64_t now = culse_now_utc_sec();
        const int64_t last = overdue ? now - 7200 : now - 60;
        if (overdue == 1) {
            culse_hub_t *first = NULL;
            assert(culse_hub_create(ini_path, &first) == CULSE_OK); /* creates the database */
            culse_hub_destroy(first);
        }
        (void)snprintf(sql, sizeof(sql),
                       "INSERT OR REPLACE INTO settings VALUES ('rollup_from',%lld);"
                       "INSERT OR REPLACE INTO settings VALUES ('rollup_at',%lld);",
                       (long long)((now / 3600) * 3600 - 3600), (long long)last);
        raw_exec(db_path, sql);

        culse_hub_t *hub = NULL;
        assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
        assert(culse_storage_last_rollup_utc(culse_hub_storage(hub)) == last);
        assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
        hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
        pthread_t hth;
        assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);
        sleep_ms(400);
        hctx.stop = 1;
        (void)pthread_join(hth, NULL);
        int64_t after = culse_storage_last_rollup_utc(culse_hub_storage(hub));
        if (overdue) assert(after >= now);
        else assert(after == last);
        culse_hub_destroy(hub);
    }

    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

#if CULSE_HAVE_SQLITE3
static void hc_ping(culse_hub_t *hub, hub_run_ctx_t *hctx, pthread_t *hth, int64_t ts) {
    hctx->stop = 1;
    (void)pthread_join(*hth, NULL);
    culse_ping_row_t p;
    memset(&p, 0, sizeof(p));
    strcpy(p.node_id, "hc-1");
    p.target_id = 1U;
    p.ts = ts;
    p.ok = 1U;
    p.rtt_us = 8000U;
    assert(culse_storage_flush_batch(culse_hub_storage(hub), NULL, 0U, &p, 1U, NULL, 0U) == CULSE_OK);
    hctx->stop = 0;
    assert(pthread_create(hth, NULL, hub_thread_fn, hctx) == 0);
}

static size_t hc_ping_count(const char *json) {
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    assert(doc != NULL);
    size_t n = yyjson_arr_size(yyjson_obj_get(yyjson_doc_get_root(doc), "pings"));
    yyjson_doc_free(doc);
    return n;
}
#endif

/*
 * History answers are cached per node and range: a repeat is served as it was, visibility is still
 * checked on every request, and changing the ping targets or deleting the node drops the cache.
 */
static void test_history_cache(void) {
#if CULSE_HAVE_SQLITE3
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_hcache_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "hcache-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    static char j1[65536], j2[65536], resp[65536];
    char sid[96];
    static const char targets[] =
        "{\"targets\":[{\"id\":1,\"name\":\"A\",\"host\":\"127.0.0.1\",\"port\":9,\"interval_sec\":30,\"enabled\":true}]}";
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"hcache-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"hc-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "POST", "/api/admin/pings", sid, targets, resp, sizeof(resp), NULL, 0U) == 200);

    const int64_t m0 = (culse_now_utc_sec() / 60 - 20) * 60;
    hc_ping(hub, &hctx, &hth, m0 + 1);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", NULL, NULL, j1, sizeof(j1), NULL, 0U) == 200);
    assert(hc_ping_count(j1) == 1U);

    /* New data does not show until the cached answer expires; admins get the same answer */
    hc_ping(hub, &hctx, &hth, m0 + 61);
    sleep_ms(1100); /* a fresh answer would carry a later "now" */
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", NULL, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(strcmp(j1, j2) == 0);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", sid, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(strcmp(j1, j2) == 0);
    /* Another range is its own entry */
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=24h", NULL, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(strstr(j2, "\"range\":\"24h\"") != NULL && hc_ping_count(j2) >= 1U);

    /* Hiding the node hides its cached history from guests at once */
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"hc-1\",\"hidden\":true}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(strcmp(resp, "{\"error\":\"not_found\"}") == 0);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", sid, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(strcmp(j1, j2) == 0);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=2h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 400);

    /* Saving the ping targets drops the cache */
    assert(http_call(port, "POST", "/api/admin/pings", sid, targets, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", sid, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(hc_ping_count(j2) == 2U);

    /* So does deleting the node: a new node with the same id starts empty */
    assert(http_call(port, "DELETE", "/api/admin/nodes/hc-1", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 404);
    assert(http_call(port, "POST", "/api/admin/nodes", sid, "{\"id\":\"hc-1\"}", resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=1h", sid, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(hc_ping_count(j2) == 0U);
    assert(http_call(port, "GET", "/api/nodes/hc-1/history?range=24h", NULL, NULL, j2, sizeof(j2), NULL, 0U) == 200);
    assert(hc_ping_count(j2) == 0U);

    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

#if CULSE_HAVE_SQLITE3
typedef struct {
    uint16_t port;
    char     ck[160];
    uint8_t *buf;
    size_t   len;
    int      status;
} backup_req_t;

static void *backup_req_thread(void *arg) {
    backup_req_t *r = arg;
    r->status = http_call_raw(r->port, "GET", "/api/admin/backup", r->ck, NULL, r->buf, 1024U * 1024U, &r->len);
    return NULL;
}

static bool dir_has_backup_file(const char *dir) {
    DIR *d = opendir(dir);
    assert(d != NULL);
    bool found = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strstr(de->d_name, ".culse-backup-") != NULL) found = true;
    }
    closedir(d);
    return found;
}
#endif

/*
 * The backup is made off the event loop: the hub keeps answering while it runs, a second one is
 * refused, and no copy is left behind when the admin leaves or the hub stops before it is done.
 */
static void test_backup_off_loop(void) {
#if CULSE_HAVE_SQLITE3
    char dir[128], ini_path[160], sec_path[160], db_path[160];
    (void)snprintf(dir, sizeof(dir), "/tmp/culse_bkoff_%ld", (long)getpid());
    (void)snprintf(ini_path, sizeof(ini_path), "%s/culse.ini", dir);
    (void)snprintf(sec_path, sizeof(sec_path), "%s/secrets.ini", dir);
    (void)snprintf(db_path, sizeof(db_path), "%s/culse.db", dir);
    assert(mkdir(dir, 0700) == 0);
    write_ini(ini_path, db_path, sec_path, NULL);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "bkoff-admin-pass") == CULSE_OK);
    assert(culse_hub_listen(hub, "127.0.0.1", 0U) == CULSE_OK);
    uint16_t port = culse_hub_port(hub);
    hub_run_ctx_t hctx = { .hub = hub, .stop = 0 };
    pthread_t hth;
    assert(pthread_create(&hth, NULL, hub_thread_fn, &hctx) == 0);

    char resp[16384], sid[96];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"username\":\"admin\",\"password\":\"bkoff-admin-pass\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    backup_req_t req;
    memset(&req, 0, sizeof(req));
    req.port = port;
    (void)snprintf(req.ck, sizeof(req.ck), "Cookie: culse_sid=%s\r\n", sid);
    req.buf = malloc(1024U * 1024U);
    assert(req.buf != NULL);

    /* 1. While a slow backup runs, the hub answers at once and refuses a second backup */
    culse_storage_set_backup_delay_ms(1500U);
    pthread_t bth;
    assert(pthread_create(&bth, NULL, backup_req_thread, &req) == 0);
    sleep_ms(300);
    uint64_t t0 = culse_now_mono_ms();
    assert(http_call(port, "GET", "/api/state", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/admin/backup", sid, NULL, resp, sizeof(resp), NULL, 0U) == 409);
    assert(strcmp(resp, "{\"error\":\"backup_running\"}") == 0);
    assert(culse_now_mono_ms() - t0 < 700ULL);
    (void)pthread_join(bth, NULL);
    assert(req.status == 200);
    culse_http_resp_t bresp;
    assert(culse_http_parse_response((const char *)req.buf, req.len, &bresp) == 0);
    if (req.len <= bresp.head_len + 16U) {
        fprintf(stderr, "backup answer cut short: %zu bytes, head %zu: %.*s\n", req.len, (size_t)bresp.head_len,
                (int)req.len, (const char *)req.buf);
    }
    assert(req.len > bresp.head_len + 16U && memcmp(req.buf + bresp.head_len, "SQLite format 3\0", 16U) == 0);
    assert(!dir_has_backup_file(dir));

    /* 2. An admin who leaves before the copy is done: it is dropped, and the next backup works */
    culse_storage_set_backup_delay_ms(500U);
    culse_conn_t *gone = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 3000U, &gone) == CULSE_OK);
    char greq[320];
    int gn = snprintf(greq, sizeof(greq),
                      "GET /api/admin/backup HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n%sContent-Length: 0\r\n\r\n",
                      port, req.ck);
    assert(culse_conn_write_all(gone, (const uint8_t *)greq, (size_t)gn) == CULSE_OK);
    sleep_ms(100);
    culse_conn_close(gone);
    sleep_ms(900);
    assert(!dir_has_backup_file(dir));
    culse_storage_set_backup_delay_ms(0U);
    assert(http_call_raw(port, "GET", "/api/admin/backup", req.ck, NULL, req.buf, 1024U * 1024U, &req.len) == 200);

    /* 3. A hub stopped while a copy is being made leaves no file behind */
    culse_storage_set_backup_delay_ms(800U);
    assert(pthread_create(&bth, NULL, backup_req_thread, &req) == 0);
    sleep_ms(200);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);
    (void)pthread_join(bth, NULL);
    assert(req.status != 200);
    sleep_ms(1000);
    assert(!dir_has_backup_file(dir));
    culse_storage_set_backup_delay_ms(0U);

    free(req.buf);
    (void)unlink(ini_path); (void)unlink(sec_path); unlink_db(db_path);
    assert(rmdir(dir) == 0);
#endif
}

int main(void) {
    test_geoip_resolution();
    test_auth_and_ratelimit();
    test_storage_rollup_ledger_backup();
    test_config_tables();
    test_schema_versions();
    test_rollup_every_series();
    test_minute_merge();
    test_rollup_resumes();
    test_damaged_db_moved_aside();
    test_tls_handshake_failure();
    test_node_tokens_and_cleanup();
    test_hub_agent_e2e_and_projection();
    test_auto_renew();
    test_mmdb_download();
    test_prod_hardening();
    test_state_machines_and_security_hardening();
    test_presence_and_grace_alerts();
    test_ping_history_and_edit_redispatch();
    test_utf8_text_limits();
    test_quota_bounds();
    test_origin_check();
    test_credential_change();
    test_login_throttling();
    test_connection_budget();
    test_flush_backoff();
    test_token_reissue();
    test_alert_test_outcome();
    test_alert_queue_and_retry();
    test_last_seen_and_start_grace();
    test_history_lost_buckets();
    test_rollup_after_restart();
    test_history_cache();
    test_backup_off_loop();
    printf("PASS: test_m3 (33 suites: geoip, auth+ratelimit, sqlite-366d+ledger+totals+backup, config-tables, "
           "schema-versions, rollup-every-series, minute-merge, rollup-resumes, damaged-db-moved-aside, "
           "tls-handshake-failure, node-tokens+cleanup, hub-agent-e2e+projection, auto-renew, mmdb-download+region, "
           "prod-hardening, state-machines+security, presence+grace-alerts, ping-hist+edit-redispatch, "
           "utf8-text-limits, quota-bounds, origin-check, credential-change, login-throttling, connection-budget, "
           "flush-backoff, token-reissue, alert-test-outcome, alert-queue+retry, last-seen+start-grace, history-lost-buckets, rollup-after-restart, history-cache, backup-off-loop)\n");
    return 0;
}
