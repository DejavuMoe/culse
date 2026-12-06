#include "culse/common.h"
#include "culse/config.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/wire.h"
#include "culse/ws.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void test_wire_roundtrip_and_fuzz(void) {
    uint8_t buf[2048];
    size_t len = 0;
    culse_wire_hdr_t hdr;

    /* 1. HELLO */
    culse_msg_hello_t h_in;
    memset(&h_in, 0, sizeof(h_in));
    strcpy(h_in.agent_ver, CULSE_VERSION);
    strcpy(h_in.os_family, "Alpine");
    strcpy(h_in.os_full, "Alpine 3.21.2 (musl)");
    strcpy(h_in.kernel, "6.12.13-0-virt");
    strcpy(h_in.arch, "x86_64");
    strcpy(h_in.virt, "KVM");
    strcpy(h_in.boot_id, "8f3c2d1e-4b7a-4910-81c9-0123456789ab");
    strcpy(h_in.ipv4, "203.0.113.7");
    strcpy(h_in.ipv6, "2001:db8:85a3::8a2e:370:7334");
    h_in.cpu_cores = 4;
    h_in.cpu_quota_milli = 2000;
    h_in.mem_total_bytes = 8ULL * 1024 * 1024 * 1024;
    h_in.swap_total_bytes = 2ULL * 1024 * 1024 * 1024;
    h_in.zram_total_bytes = 4ULL * 1024 * 1024 * 1024;
    h_in.disk_total_bytes = 256ULL * 1024 * 1024 * 1024;

    assert(culse_wire_encode_hello(42U, &h_in, buf, sizeof(buf), &len) == CULSE_OK);
    culse_msg_hello_t h_out;
    assert(culse_wire_decode_hello(buf, len, &hdr, &h_out) == CULSE_OK);
    assert(hdr.seq == 42U && hdr.type == CULSE_MSG_HELLO);
    assert(strcmp(h_out.os_full, "Alpine 3.21.2 (musl)") == 0);
    assert(h_out.zram_total_bytes == h_in.zram_total_bytes);
    assert(strcmp(h_out.ipv4, "203.0.113.7") == 0);
    assert(strcmp(h_out.ipv6, "2001:db8:85a3::8a2e:370:7334") == 0);

    /* Reject truncated & trailing garbage */
    assert(culse_wire_decode_hello(buf, len - 1U, &hdr, &h_out) == CULSE_ERR_PROTO);
    buf[len] = 0xAA;
    assert(culse_wire_decode_hello(buf, len + 1U, &hdr, &h_out) == CULSE_ERR_PROTO);

    /* 2. METRICS (with SWAP + ZRAM) */
    culse_msg_metrics_t m_in = {
        .ts_mono_ms = 123456789ULL,
        .uptime_sec = 86400ULL * 64ULL,
        .cpu_permille = 275U,
        .load1_x100 = 42U,
        .load5_x100 = 38U,
        .load15_x100 = 31U,
        .mem_used_bytes = 3110ULL * 1024 * 1024,
        .mem_total_bytes = 8192ULL * 1024 * 1024,
        .swap_used_bytes = 120ULL * 1024 * 1024,
        .swap_total_bytes = 2048ULL * 1024 * 1024,
        .zram_orig_bytes = 980ULL * 1024 * 1024,
        .zram_compr_bytes = 342ULL * 1024 * 1024,
        .zram_mem_bytes = 360ULL * 1024 * 1024,
        .zram_total_bytes = 4096ULL * 1024 * 1024,
        .disk_used_bytes = 105ULL * 1024 * 1024 * 1024,
        .disk_total_bytes = 256ULL * 1024 * 1024 * 1024,
        .net_rx_bps = 420000ULL,
        .net_tx_bps = 185000ULL,
        .net_rx_total = 999999999ULL,
        .net_tx_total = 888888888ULL,
        .iface_hash = 0xdeadbeefcafebabeULL,
        .tcp_conns = 142U,
        .udp_conns = 18U,
        .procs = 114U
    };
    assert(culse_wire_encode_metrics(99U, &m_in, buf, sizeof(buf), &len) == CULSE_OK);
    assert(len < 200U); /* compact binary */
    culse_msg_metrics_t m_out;
    assert(culse_wire_decode_metrics(buf, len, &hdr, &m_out) == CULSE_OK);
    assert(hdr.seq == 99U);
    assert(m_out.cpu_permille == 275U);
    assert(m_out.zram_orig_bytes == m_in.zram_orig_bytes);
    assert(m_out.zram_compr_bytes == m_in.zram_compr_bytes);
    assert(m_out.iface_hash == 0xdeadbeefcafebabeULL);

    /* Reject out-of-range cpu_permille */
    m_in.cpu_permille = 1001U;
    assert(culse_wire_encode_metrics(100U, &m_in, buf, sizeof(buf), &len) == CULSE_ERR_INVAL);

    /* 3. PING_RESULT */
    culse_msg_ping_result_t pr_in = {
        .count = 2,
        .items = {
            { .target_id = 1, .rtt_us = 38200U, .ok = 1 },
            { .target_id = 2, .rtt_us = 0U, .ok = 0 }
        }
    };
    assert(culse_wire_encode_ping_result(7U, &pr_in, buf, sizeof(buf), &len) == CULSE_OK);
    culse_msg_ping_result_t pr_out;
    assert(culse_wire_decode_ping_result(buf, len, &hdr, &pr_out) == CULSE_OK);
    assert(pr_out.count == 2 && pr_out.items[0].rtt_us == 38200U && pr_out.items[1].ok == 0);

    /* 4. ACK */
    culse_msg_ack_t ack_in = {
        .status = 0,
        .report_interval_ms = 2000U,
        .ping_keepalive_ms = 25000U,
        .server_utc_sec = 1796473000LL
    };
    assert(culse_wire_encode_ack(1U, &ack_in, buf, sizeof(buf), &len) == CULSE_OK);
    culse_msg_ack_t ack_out;
    assert(culse_wire_decode_ack(buf, len, &hdr, &ack_out) == CULSE_OK);
    assert(ack_out.server_utc_sec == ack_in.server_utc_sec);

    /* 5. PING_CONFIG */
    culse_msg_ping_config_t pc_in;
    memset(&pc_in, 0, sizeof(pc_in));
    pc_in.count = 2;
    pc_in.items[0].target_id = 1;
    pc_in.items[0].port = 443;
    pc_in.items[0].interval_sec = 30;
    strcpy(pc_in.items[0].host, "113.108.81.189");
    pc_in.items[1].target_id = 2;
    pc_in.items[1].port = 443;
    pc_in.items[1].interval_sec = 30;
    strcpy(pc_in.items[1].host, "210.21.196.6");

    assert(culse_wire_encode_ping_config(2U, &pc_in, buf, sizeof(buf), &len) == CULSE_OK);
    culse_msg_ping_config_t pc_out;
    assert(culse_wire_decode_ping_config(buf, len, &hdr, &pc_out) == CULSE_OK);
    assert(pc_out.count == 2 && strcmp(pc_out.items[1].host, "210.21.196.6") == 0);

    /* Deterministic fuzz against all decoders */
    uint32_t seed = 0x12345678U;
    for (int iter = 0; iter < 500; iter++) {
        size_t flen = (size_t)(seed % 256U);
        for (size_t j = 0; j < flen; j++) {
            seed = seed * 1664525U + 1013904223U;
            buf[j] = (uint8_t)(seed >> 24U);
        }
        (void)culse_wire_decode_hello(buf, flen, &hdr, &h_out);
        (void)culse_wire_decode_metrics(buf, flen, &hdr, &m_out);
        (void)culse_wire_decode_ping_result(buf, flen, &hdr, &pr_out);
        (void)culse_wire_decode_ack(buf, flen, &hdr, &ack_out);
        (void)culse_wire_decode_ping_config(buf, flen, &hdr, &pc_out);
    }
}

static void test_ws_rfc6455(void) {
    /* RFC 6455 section 1.3 canonical test vector */
    char accept[CULSE_WS_ACCEPT_B64_LEN + 1U];
    assert(culse_ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==", accept, sizeof(accept)) == CULSE_OK);
    assert(strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);

    char ckey[CULSE_WS_KEY_B64_LEN + 1U];
    assert(culse_ws_make_client_key(ckey, sizeof(ckey)) == CULSE_OK);
    assert(strlen(ckey) == CULSE_WS_KEY_B64_LEN);

    /* Masked client frame with 16-bit extended payload (> 126 bytes) */
    uint8_t payload[300];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)(i & 0xFFU);

    uint8_t wire[512];
    size_t wlen = 0;
    assert(culse_ws_encode_frame(CULSE_WS_OP_BINARY, true, true, payload, sizeof(payload),
                                 wire, sizeof(wire), &wlen) == CULSE_OK);

    /* Partial buffer -> NEED_MORE */
    culse_ws_frame_t f;
    assert(culse_ws_decode_frame(wire, 1U, true, &f) == CULSE_WS_DEC_NEED_MORE);
    assert(culse_ws_decode_frame(wire, wlen - 1U, true, &f) == CULSE_WS_DEC_NEED_MORE);

    /* Wrong mask expectation -> ERR */
    assert(culse_ws_decode_frame(wire, wlen, false, &f) == CULSE_WS_DEC_ERR);

    /* Valid decode + in-place unmask */
    assert(culse_ws_decode_frame(wire, wlen, true, &f) == CULSE_WS_DEC_OK);
    assert(f.fin && f.opcode == CULSE_WS_OP_BINARY && f.payload_len == sizeof(payload));
    culse_ws_unmask(wire + f.header_len, f.payload_len, f.mask_key);
    assert(memcmp(wire + f.header_len, payload, sizeof(payload)) == 0);

    /* Reject RSV bit */
    wire[0] |= 0x40U;
    assert(culse_ws_decode_frame(wire, wlen, true, &f) == CULSE_WS_DEC_ERR);

    /* Reject fragmented PING */
    assert(culse_ws_encode_frame(CULSE_WS_OP_PING, false, true, NULL, 0, wire, sizeof(wire), &wlen) == CULSE_ERR_PROTO);

    /* Reject > 64KB payload on standard encoder */
    assert(culse_ws_encode_frame(CULSE_WS_OP_BINARY, true, false, payload, CULSE_MAX_FRAME_BYTES + 1U,
                                 wire, sizeof(wire), &wlen) == CULSE_ERR_LIMIT);

    /* Outbound large /ws/live text frame (> 64KB uses 64-bit extended length 127) */
    size_t big_len = 70000U;
    uint8_t *big_in = calloc(1U, big_len);
    uint8_t *big_out = malloc(CULSE_WS_MAX_HDR_BYTES + big_len);
    assert(big_in != NULL && big_out != NULL);
    memset(big_in, 'a', big_len);
    assert(culse_ws_encode_frame_ex(CULSE_WS_OP_TEXT, true, false, big_in, big_len,
                                    CULSE_MAX_LIVE_FRAME_BYTES, big_out,
                                    CULSE_WS_MAX_HDR_BYTES + big_len, &wlen) == CULSE_OK);
    assert(wlen == 10U + big_len && big_out[0] == 0x81U && big_out[1] == 127U);
    assert(culse_ws_decode_frame(big_out, wlen, false, &f) == CULSE_WS_DEC_ERR); /* inbound stays capped at 64KB */
    free(big_in);
    free(big_out);
}

static void test_http_and_url(void) {
    const char *req_raw =
        "GET /ws/agent?probe=1 HTTP/1.1\r\n"
        "Host: probe.example.com\r\n"
        "User-Agent: culse/0.1.3\r\n"
        "Authorization: Bearer tok_abc_123\r\n"
        "Cookie: theme=green; culse_sid=sess_9981; other=1\r\n"
        "\r\n";

    culse_http_req_t req;
    assert(culse_http_parse_request(req_raw, strlen(req_raw), &req) == CULSE_HTTP_OK);
    assert(strcmp(req.method, "GET") == 0);
    assert(strcmp(req.path, "/ws/agent") == 0);
    assert(strcmp(req.query, "probe=1") == 0);

    const char *ua = NULL;
    size_t ualen = 0;
    assert(culse_http_header_get(req.headers, req.num_headers, "user-agent", &ua, &ualen));
    assert(ualen == strlen(CULSE_USER_AGENT) && memcmp(ua, CULSE_USER_AGENT, ualen) == 0);

    char tok[64];
    assert(culse_http_bearer_token(req.headers, req.num_headers, tok, sizeof(tok)));
    assert(strcmp(tok, "tok_abc_123") == 0);

    char sid[64];
    assert(culse_http_cookie_get(req.headers, req.num_headers, "culse_sid", sid, sizeof(sid)));
    assert(strcmp(sid, "sess_9981") == 0);

    const char *resp_raw =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
        "\r\n";
    culse_http_resp_t resp;
    assert(culse_http_parse_response(resp_raw, strlen(resp_raw), &resp) == 0);
    assert(resp.status_code == 101);

    culse_url_t u;
    assert(culse_url_parse("wss://hub.example.com/ws/agent", &u) == CULSE_OK);
    assert(u.is_tls && u.port == 443 && strcmp(u.host, "hub.example.com") == 0 && strcmp(u.path, "/ws/agent") == 0);

    assert(culse_url_parse("ws://[::1]:8080/ws/agent", &u) == CULSE_OK);
    assert(!u.is_tls && u.port == 8080 && strcmp(u.host, "::1") == 0);

    assert(culse_url_parse("ftp://bad.example.com/", &u) == CULSE_ERR_INVAL);

    /* Host header formatting (default port elided, non-default appended, IPv6 bracketed) */
    char hbuf[160];
    assert(culse_http_format_host("example.com", 443U, true, hbuf, sizeof(hbuf)) && strcmp(hbuf, "example.com") == 0);
    assert(culse_http_format_host("example.com", 8443U, true, hbuf, sizeof(hbuf)) && strcmp(hbuf, "example.com:8443") == 0);
    assert(culse_http_format_host("::1", 80U, false, hbuf, sizeof(hbuf)) && strcmp(hbuf, "[::1]") == 0);
    assert(culse_http_format_host("::1", 8080U, false, hbuf, sizeof(hbuf)) && strcmp(hbuf, "[::1]:8080") == 0);

    /* Shared public IPv4 classifier & CR/LF string sanitization */
    assert(culse_ipv4_str_is_public("1.1.1.1"));
    assert(!culse_ipv4_str_is_public("10.0.0.5"));
    assert(!culse_ipv4_str_is_public("100.64.0.1"));
    assert(!culse_ipv4_str_is_public("127.0.0.1"));
    char clean[32];
    culse_strlcpy_clean(clean, sizeof(clean), "sec\r\nX-Evil: 1\x01ok");
    assert(strcmp(clean, "secX-Evil: 1ok") == 0);
}

static void write_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "w");
    assert(fp != NULL);
    fputs(text, fp);
    assert(fclose(fp) == 0);
}

static void test_config_install_keys_only(void) {
    culse_config_t cfg;
    culse_config_init_defaults(&cfg);
    /* Out of the box the hub answers on loopback only, port 28080, behind a reverse proxy */
    assert(strcmp(cfg.listen_addr, "127.0.0.1") == 0 && cfg.listen_port == 28080U);
    assert(strcmp(cfg.sqlite_path, "/var/lib/culse/culse.db") == 0);
    assert(strcmp(cfg.secrets_file, "/etc/culse/secrets.ini") == 0);
    /* A fresh configuration has no nodes and no TCPing targets */
    assert(cfg.node_count == 0U && cfg.ping_count == 0U);
    assert(strcmp(cfg.site_title, "culse") == 0 && cfg.theme == CULSE_THEME_AUTO && cfg.globe_default_open);
    assert(cfg.mmdb_url[0] == '\0' && cfg.webhook_url[0] == '\0' && cfg.telegram_chat_id[0] == '\0');
    assert(cfg.offline_grace_sec == 90U && cfg.traffic_warn_pct == 85U && cfg.expiry_warn_days == 7U);

    char path[128];
    (void)snprintf(path, sizeof(path), "/tmp/culse_cfg_%ld.ini", (long)getpid());
    size_t ignored = 99U;

    /* The file as the installer writes it */
    write_text(path,
               "# culse\n"
               "[hub]\n"
               "listen_addr = 0.0.0.0\n"
               "listen_port = 9000\n"
               "sqlite_path = /srv/culse/data.db\n"
               "secrets_file = /srv/culse/secrets.ini\n");
    assert(culse_config_load(path, &cfg, &ignored) == CULSE_OK && ignored == 0U);
    assert(strcmp(cfg.listen_addr, "0.0.0.0") == 0 && cfg.listen_port == 9000U);
    assert(strcmp(cfg.sqlite_path, "/srv/culse/data.db") == 0);
    assert(strcmp(cfg.secrets_file, "/srv/culse/secrets.ini") == 0);

    /* A bad port keeps the default; a missing file and a broken section header are told apart */
    write_text(path, "[hub]\nlisten_port = 70000\n");
    assert(culse_config_load(path, &cfg, NULL) == CULSE_OK && cfg.listen_port == 28080U);
    write_text(path, "[hub\nlisten_port = 9000\n");
    assert(culse_config_load(path, &cfg, &ignored) == CULSE_ERR_PROTO);
    assert(culse_config_load("/tmp/culse_cfg_does_not_exist.ini", &cfg, &ignored) == CULSE_ERR_IO && ignored == 0U);
    assert(cfg.listen_port == 28080U);
    assert(culse_config_load(NULL, &cfg, &ignored) == CULSE_ERR_INVAL && ignored == 0U);

    /*
     * Site, GeoIP, alert, TCPing and node entries have no meaning in this file: they are set in the
     * back office and stored in the database. A file that carries them anyway yields the four
     * install-time keys and plain defaults for everything else.
     */
    write_text(path,
               "[hub]\n"
               "listen_addr = 127.0.0.1\n"
               "listen_port = 8080\n"
               "site_title = culse-lab\n"
               "theme = dark\n"
               "globe_default_open = false\n"
               "sqlite_path = /srv/culse/data.db\n"
               "secrets_file = /srv/culse/secrets.ini\n"
               "\n[geoip]\n"
               "mode = mmdb\n"
               "mmdb_path = /var/lib/culse/GeoLite2-Country.mmdb\n"
               "mmdb_url = https://dl.example.org/geo/GeoLite2-City.mmdb\n"
               "\n[alerts]\n"
               "offline_grace_sec = 120\n"
               "traffic_warn_pct = 90\n"
               "expiry_warn_days = 14\n"
               "telegram_chat_id = -100123456\n"
               "webhook_url = https://hooks.example/culse\n"
               "\n[ping.1]\n"
               "name = CU\n"
               "host = 210.21.196.6\n"
               "port = 443\n"
               "\n[node.at-vie]\n"
               "name = Netcup VIE\n"
               "region = AT\n"
               "priority = 5\n"
               "price = 719.4\n"
               "expires_at = 2027-03-31\n"
               "private_remark = contract 42\n");
    assert(culse_config_load(path, &cfg, &ignored) == CULSE_OK);
    assert(ignored == 3U + 3U + 5U + 3U + 6U);
    assert(strcmp(cfg.listen_addr, "127.0.0.1") == 0 && cfg.listen_port == 8080U);
    assert(strcmp(cfg.sqlite_path, "/srv/culse/data.db") == 0 && strcmp(cfg.secrets_file, "/srv/culse/secrets.ini") == 0);
    assert(strcmp(cfg.site_title, "culse") == 0 && cfg.theme == CULSE_THEME_AUTO && cfg.globe_default_open);
    assert(cfg.mmdb_url[0] == '\0' && cfg.webhook_url[0] == '\0' && cfg.telegram_chat_id[0] == '\0');
    assert(cfg.offline_grace_sec == 90U && cfg.traffic_warn_pct == 85U && cfg.expiry_warn_days == 7U);
    assert(cfg.node_count == 0U && cfg.ping_count == 0U);
    (void)unlink(path);

    /* Enum and value helpers shared by the API and the database loader */
    assert(culse_theme_from_str("light") == CULSE_THEME_LIGHT && culse_theme_from_str("dark") == CULSE_THEME_DARK);
    assert(strcmp(culse_theme_to_str(CULSE_THEME_LIGHT), "light") == 0);
    assert(strcmp(culse_theme_to_str(CULSE_THEME_AUTO), "auto") == 0);
    assert(culse_theme_from_str("bogus") == CULSE_THEME_AUTO && culse_theme_from_str(NULL) == CULSE_THEME_AUTO);
    assert(culse_bill_cycle_from_str("3year") == CULSE_CYCLE_3YEAR);
    assert(culse_bill_cycle_from_str("bogus") == CULSE_CYCLE_MONTH);
    assert(strcmp(culse_bill_cycle_to_str(CULSE_CYCLE_ONCE), "once") == 0);
    assert(culse_billing_mode_from_str("outbound") == CULSE_BILL_OUTBOUND);
    assert(culse_billing_mode_from_str("max") == CULSE_BILL_MAX);
    assert(culse_billing_mode_from_str("bogus") == CULSE_BILL_BOTH && culse_billing_mode_from_str(NULL) == CULSE_BILL_BOTH);
    char cur[4];
    culse_currency_normalize(cur, "XYZ");
    assert(strcmp(cur, "USD") == 0);
    assert(culse_priority_clamp(0) == 0 && culse_priority_clamp(42) == 42 && culse_priority_clamp(-7) == -7);
    assert(culse_priority_clamp(9999) == 9999 && culse_priority_clamp(10000) == 9999);
    assert(culse_priority_clamp(-9999) == -9999 && culse_priority_clamp(-10000) == -9999);
    assert(culse_priority_clamp(INT64_MAX) == 9999 && culse_priority_clamp(INT64_MIN) == -9999);

    culse_node_cfg_t fresh;
    culse_node_cfg_init(&fresh, "new-1");
    assert(strcmp(fresh.id, "new-1") == 0 && strcmp(fresh.name, "new-1") == 0 && fresh.priority == 0);
    assert(!fresh.hidden && fresh.region[0] == '\0' && !fresh.has_coords && fresh.auto_renew);
    assert(fresh.reset_day == 1U && strcmp(fresh.currency, "USD") == 0 && fresh.bill_cycle == CULSE_CYCLE_MONTH);
}

static void expect_renew(const char *expires, culse_bill_cycle_t cycle, const char *today, const char *want) {
    char out[11] = "untouched";
    bool got = culse_bill_next_expiry(expires, cycle, today, out);
    if (want == NULL) {
        assert(!got);
        assert(strcmp(out, "untouched") == 0);
    } else {
        assert(got);
        assert(strcmp(out, want) == 0);
    }
}

static void test_bill_next_expiry(void) {
    assert(culse_bill_cycle_months(CULSE_CYCLE_MONTH) == 1U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_QUARTER) == 3U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_HALFYEAR) == 6U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_YEAR) == 12U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_2YEAR) == 24U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_3YEAR) == 36U);
    assert(culse_bill_cycle_months(CULSE_CYCLE_ONCE) == 0U);

    /* One period is enough when it already reaches today */
    expect_renew("2026-11-20", CULSE_CYCLE_MONTH, "2026-12-06", "2026-12-20");
    expect_renew("2026-12-05", CULSE_CYCLE_MONTH, "2026-12-06", "2027-01-05");
    expect_renew("2026-12-05", CULSE_CYCLE_QUARTER, "2026-12-06", "2027-03-05");
    expect_renew("2026-12-05", CULSE_CYCLE_HALFYEAR, "2026-12-06", "2027-06-05");
    expect_renew("2026-12-05", CULSE_CYCLE_YEAR, "2026-12-06", "2027-12-05");
    expect_renew("2026-12-05", CULSE_CYCLE_2YEAR, "2026-12-06", "2028-12-05");
    expect_renew("2026-12-05", CULSE_CYCLE_3YEAR, "2026-12-06", "2029-12-05");

    /* The renewed date may be today itself */
    expect_renew("2026-11-06", CULSE_CYCLE_MONTH, "2026-12-06", "2026-12-06");

    /* Not expired: a future date, and today, are both left alone */
    expect_renew("2027-01-15", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026-12-06", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026-12-06", CULSE_CYCLE_YEAR, "2026-12-06", NULL);

    /* A one-off purchase never renews */
    expect_renew("2020-01-01", CULSE_CYCLE_ONCE, "2026-12-06", NULL);

    /* Month-end clamp, always measured from the original day so it does not drift to the 28th */
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "2026-02-10", "2026-02-28");
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "2026-03-01", "2026-03-31");
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "2026-04-15", "2026-04-30");
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "2026-04-30", "2026-04-30");
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "2026-05-01", "2026-05-31");
    expect_renew("2026-08-31", CULSE_CYCLE_QUARTER, "2026-09-01", "2026-11-30");

    /* Leap years: Feb 29 exists in 2028 and 2000, not in 2027 or 2100 */
    expect_renew("2028-01-31", CULSE_CYCLE_MONTH, "2028-02-05", "2028-02-29");
    expect_renew("2027-01-31", CULSE_CYCLE_MONTH, "2027-02-05", "2027-02-28");
    expect_renew("2024-02-29", CULSE_CYCLE_YEAR, "2024-03-01", "2025-02-28");
    expect_renew("2024-02-29", CULSE_CYCLE_YEAR, "2027-06-01", "2028-02-29");
    expect_renew("2096-02-29", CULSE_CYCLE_YEAR, "2099-03-01", "2100-02-28");
    expect_renew("1999-01-31", CULSE_CYCLE_MONTH, "2000-02-01", "2000-02-29");

    /* Catching up over many missed periods, across year boundaries */
    expect_renew("2024-03-15", CULSE_CYCLE_MONTH, "2026-12-06", "2026-12-15");
    expect_renew("2024-03-05", CULSE_CYCLE_MONTH, "2026-12-06", "2027-01-05");
    expect_renew("2023-11-30", CULSE_CYCLE_QUARTER, "2026-12-06", "2027-02-28");
    expect_renew("2019-07-01", CULSE_CYCLE_HALFYEAR, "2026-12-06", "2027-01-01");
    expect_renew("2015-12-07", CULSE_CYCLE_3YEAR, "2026-12-06", "2027-12-07");
    expect_renew("2015-12-06", CULSE_CYCLE_3YEAR, "2026-12-07", "2027-12-06");

    /* Garbage in either date changes nothing */
    expect_renew("", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026-13-01", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026-02-30", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026/01/31", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("26-1-31", CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    expect_renew("2026-01-31", CULSE_CYCLE_MONTH, "tomorrow", NULL);
    expect_renew(NULL, CULSE_CYCLE_MONTH, "2026-12-06", NULL);
    assert(!culse_bill_next_expiry("2026-01-31", CULSE_CYCLE_MONTH, "2026-12-06", NULL));
}

static void test_tcp_ws_wire_loopback(void) {
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(srv >= 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral */

    assert(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(srv, 4) == 0);

    socklen_t alen = sizeof(addr);
    assert(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0);
    uint16_t port = ntohs(addr.sin_port);

    culse_conn_t *cli = NULL;
    assert(culse_conn_connect("127.0.0.1", port, false, 2000U, &cli) == CULSE_OK);
    assert(cli != NULL && culse_conn_fd(cli) >= 0);

    int peer = accept(srv, NULL, NULL);
    assert(peer >= 0);

    /* Client encodes METRICS inside a masked WS binary frame and sends over TCP */
    culse_msg_metrics_t m_in;
    memset(&m_in, 0, sizeof(m_in));
    m_in.cpu_permille = 512U;
    m_in.zram_orig_bytes = 512ULL * 1024 * 1024;
    m_in.zram_compr_bytes = 170ULL * 1024 * 1024;

    uint8_t payload[256], frame[300];
    size_t plen = 0, flen = 0;
    assert(culse_wire_encode_metrics(77U, &m_in, payload, sizeof(payload), &plen) == CULSE_OK);
    assert(culse_ws_encode_frame(CULSE_WS_OP_BINARY, true, true, payload, plen,
                                 frame, sizeof(frame), &flen) == CULSE_OK);
    assert(culse_conn_write_all(cli, frame, flen) == CULSE_OK);

    /* Server reads frame, unmasks, decodes METRICS */
    uint8_t rbuf[512];
    size_t got = 0;
    while (got < flen) {
        ssize_t n = recv(peer, rbuf + got, sizeof(rbuf) - got, 0);
        assert(n > 0);
        got += (size_t)n;
    }
    culse_ws_frame_t wf;
    assert(culse_ws_decode_frame(rbuf, got, true, &wf) == CULSE_WS_DEC_OK);
    culse_ws_unmask(rbuf + wf.header_len, wf.payload_len, wf.mask_key);

    culse_wire_hdr_t hdr;
    culse_msg_metrics_t m_out;
    assert(culse_wire_decode_metrics(rbuf + wf.header_len, wf.payload_len, &hdr, &m_out) == CULSE_OK);
    assert(hdr.seq == 77U && m_out.cpu_permille == 512U && m_out.zram_compr_bytes == m_in.zram_compr_bytes);

    close(peer);
    culse_conn_close(cli);
    close(srv);
    /* Days-until helper for expiry reminders */
    int d = 0;
    assert(culse_ymd_days_until("2026-03-01", "2026-03-01", &d) && d == 0);
    assert(culse_ymd_days_until("2026-03-08", "2026-03-01", &d) && d == 7);
    assert(culse_ymd_days_until("2024-03-01", "2024-02-28", &d) && d == 2); /* leap year */
    assert(culse_ymd_days_until("2025-03-01", "2025-02-28", &d) && d == 1); /* non-leap year */
    assert(culse_ymd_days_until("2026-02-28", "2026-03-01", &d) && d == -1);
    assert(!culse_ymd_days_until("2026-02-29", "2026-03-01", &d));
    assert(!culse_ymd_days_until("", "2026-03-01", &d));
}

int main(void) {
    test_wire_roundtrip_and_fuzz();
    test_ws_rfc6455();
    test_http_and_url();
    test_config_install_keys_only();
    test_bill_next_expiry();
    test_tcp_ws_wire_loopback();
    printf("PASS: test_m1 (6 suites: wire+fuzz, ws-rfc6455, http+url, ini-install-keys-only, bill-next-expiry, tcp-loopback)\n");
    return 0;
}
