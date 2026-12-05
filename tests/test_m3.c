#include "culse/agent_client.h"
#include "culse/auth.h"
#include "culse/config.h"
#include "culse/geoip.h"
#include "culse/http.h"
#include "culse/hub.h"
#include "culse/net.h"
#include "culse/storage.h"

#include "yyjson.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void test_geoip_resolution(void) {
    culse_geoip_t *g = culse_geoip_open(CULSE_GEOIP_MANUAL, NULL);
    assert(g != NULL);
    assert(!culse_geoip_is_mmdb_active(g));

    culse_geo_result_t r;
    culse_geoip_resolve(g, "at", false, 0.0, 0.0, "185.218.144.27", &r);
    assert(strcmp(r.region, "AT") == 0);
    assert(strcmp(r.source, "manual") == 0);
    assert(r.has_coords && r.lat > 45.0 && r.lon > 10.0);

    culse_geoip_resolve(g, "JP", true, 35.12, 139.45, NULL, &r);
    assert(r.has_coords && r.lat > 35.0 && r.lat < 35.2);

    culse_geoip_resolve(g, "", false, 0.0, 0.0, "127.0.0.1", &r);
    assert(strcmp(r.source, "none") == 0 && !r.has_coords);

    culse_geoip_close(g);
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

    /* Verify file permission is 0600 */
    struct stat st;
    assert(stat(sec_path, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    char sid[CULSE_SID_HEX_LEN + 1U];
    assert(culse_auth_login(&auth, "10.0.0.1", "admin-pass-123", sid) == CULSE_OK);
    assert(culse_auth_verify_session(&auth, sid) == true);
    culse_auth_logout(&auth, sid);
    assert(culse_auth_verify_session(&auth, sid) == false);

    /* Brute-force rate limit: 5 failures -> 6th returns CULSE_ERR_LIMIT */
    for (int i = 0; i < 5; i++) {
        assert(culse_auth_login(&auth, "10.0.0.99", "wrong", sid) == CULSE_ERR_AUTH);
    }
    assert(culse_auth_login(&auth, "10.0.0.99", "admin-pass-123", sid) == CULSE_ERR_LIMIT);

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
    rows[0].m.cpu_permille = 250U;
    rows[0].m.mem_used_bytes = 2048ULL * 1024 * 1024;
    rows[0].m.mem_total_bytes = 4096ULL * 1024 * 1024;
    rows[0].m.net_rx_bps = 100000ULL;

    /* Older point (10 days ago -> should prune from 1m, remain in 10m & 1h) */
    strcpy(rows[1].node_id, "at-vie");
    rows[1].ts = now - 10LL * 86400LL;
    rows[1].m.cpu_permille = 500U;
    rows[1].m.mem_used_bytes = 3072ULL * 1024 * 1024;
    rows[1].m.mem_total_bytes = 4096ULL * 1024 * 1024;

    /* Expired point (400 days ago -> pruned from all tiers) */
    strcpy(rows[2].node_id, "at-vie");
    rows[2].ts = now - 400LL * 86400LL;
    rows[2].m.cpu_permille = 900U;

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

    assert(culse_storage_flush_batch(db, rows, 3U, NULL, 0U, &led, 1U) == CULSE_OK);
    assert(culse_storage_rollup_and_prune(db, now) == CULSE_OK);

    culse_hist_point_t pts[64];
    size_t cnt = 0;
    assert(culse_storage_query_metrics(db, "at-vie", "1h", now, true, pts, 64U, &cnt) == CULSE_OK);
    assert(cnt == 1U && pts[0].cpu_avg == 250U);

    assert(culse_storage_query_metrics(db, "at-vie", "1y", now, true, pts, 64U, &cnt) == CULSE_OK);
    assert(cnt == 2U); /* 400d row pruned; 10d and 10m rows preserved in 1h tier */

    culse_traffic_ledger_t loaded;
    assert(culse_storage_load_ledger(db, "at-vie", &loaded) == true);
    assert(loaded.rx_bytes == 700ULL && loaded.tx_bytes == 500ULL);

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

static void test_hub_agent_e2e_and_projection(void) {
    char ini_path[128], sec_path[128], db_path[128];
    long pid = (long)getpid();
    (void)snprintf(ini_path, sizeof(ini_path), "/tmp/culse_e2e_%ld.ini", pid);
    (void)snprintf(sec_path, sizeof(sec_path), "/tmp/culse_e2e_sec_%ld.ini", pid);
    (void)snprintf(db_path,  sizeof(db_path),  "/tmp/culse_e2e_%ld.db", pid);
    (void)unlink(ini_path); (void)unlink(sec_path); (void)unlink(db_path);

    culse_config_t cfg;
    culse_config_init_defaults(&cfg);
    strcpy(cfg.sqlite_path, db_path);
    strcpy(cfg.secrets_file, sec_path);
    cfg.node_count = 2;

    strcpy(cfg.nodes[0].id, "pub-1");
    strcpy(cfg.nodes[0].name, "Public VIE");
    strcpy(cfg.nodes[0].group, "prod");
    strcpy(cfg.nodes[0].region, "AT");
    cfg.nodes[0].hidden = false;
    cfg.nodes[0].traffic_quota_gb = 1000;
    cfg.nodes[0].reset_day = 1;
    strcpy(cfg.nodes[0].price, "EUR 7.50/mo");
    strcpy(cfg.nodes[0].public_remark, "Public EU node");
    strcpy(cfg.nodes[0].private_remark, "TOP_SECRET_REMARK");

    strcpy(cfg.nodes[1].id, "priv-1");
    strcpy(cfg.nodes[1].name, "Hidden Vault");
    strcpy(cfg.nodes[1].group, "internal");
    strcpy(cfg.nodes[1].region, "US");
    cfg.nodes[1].hidden = true;
    strcpy(cfg.nodes[1].private_remark, "VAULT_SECRET");

    assert(culse_config_save_atomic(ini_path, &cfg) == CULSE_OK);

    assert(setenv("CULSE_ADMIN_PASSWORD", "e2e-admin-secret", 1) == 0);
    culse_hub_t *hub = NULL;
    assert(culse_hub_create(ini_path, &hub) == CULSE_OK);
    culse_hub_auth(hub)->argon2_mem_kib = 1024U;
    culse_hub_auth(hub)->argon2_passes = 2U;
    assert(culse_auth_set_password(culse_hub_auth(hub), "e2e-admin-secret") == CULSE_OK);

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
    char resp[16384];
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
    assert(strstr(resp, "\"EUR 7.50/mo\"") == NULL);
    assert(strstr(resp, "\"price\"") == NULL);
    assert(strstr(resp, "\"ip\"") == NULL);

    /* Guest history window enforcement: 24h allowed, 1h & 1y & hidden node forbidden */
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=24h", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1h",  NULL, NULL, resp, sizeof(resp), NULL, 0U) == 403);
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1y",  NULL, NULL, resp, sizeof(resp), NULL, 0U) == 403);
    assert(http_call(port, "GET", "/api/nodes/priv-1/history?range=24h", NULL, NULL, resp, sizeof(resp), NULL, 0U) == 403);

    /* Admin endpoint requires auth */
    assert(http_call(port, "POST", "/api/admin/nodes", NULL, "{\"id\":\"x\"}", resp, sizeof(resp), NULL, 0U) == 401);

    /* Login as Admin */
    char sid[128];
    assert(http_call(port, "POST", "/api/login", NULL, "{\"password\":\"e2e-admin-secret\"}",
                     resp, sizeof(resp), sid, sizeof(sid)) == 200);
    assert(strlen(sid) == CULSE_SID_HEX_LEN);

    /* Admin sees hidden node + sensitive fields + 1h & 1y history */
    assert(http_call(port, "GET", "/api/state", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"is_admin\":true") != NULL);
    assert(strstr(resp, "\"priv-1\"") != NULL);
    assert(strstr(resp, "\"TOP_SECRET_REMARK\"") != NULL);
    assert(strstr(resp, "\"EUR 7.50/mo\"") != NULL);
    assert(strstr(resp, "\"ip\":\"127.0.0.1\"") != NULL);

    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1h", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);
    assert(http_call(port, "GET", "/api/nodes/pub-1/history?range=1y", sid, NULL, resp, sizeof(resp), NULL, 0U) == 200);

    /* Admin creates a new node -> receives one-time bearer token */
    assert(http_call(port, "POST", "/api/admin/nodes", sid,
                     "{\"id\":\"jp-1\",\"name\":\"Tokyo\",\"region\":\"JP\",\"billing_mode\":\"outbound\",\"traffic_quota_gb\":2000}",
                     resp, sizeof(resp), NULL, 0U) == 200);
    assert(strstr(resp, "\"token\":\"culse_tk_") != NULL);

    actx.stop = 1;
    (void)pthread_join(ath, NULL);
    hctx.stop = 1;
    (void)pthread_join(hth, NULL);
    culse_hub_destroy(hub);

    char wal[140], shm[140];
    (void)snprintf(wal, sizeof(wal), "%s-wal", db_path);
    (void)snprintf(shm, sizeof(shm), "%s-shm", db_path);
    (void)unlink(ini_path); (void)unlink(sec_path); (void)unlink(db_path);
    (void)unlink(wal); (void)unlink(shm);
}

int main(void) {
    test_geoip_resolution();
    test_auth_and_ratelimit();
    test_storage_rollup_ledger_backup();
    test_hub_agent_e2e_and_projection();
    printf("PASS: test_m3 (4 suites: geoip, auth+ratelimit, sqlite-366d+ledger+backup, hub-agent-e2e+projection)\n");
    return 0;
}
