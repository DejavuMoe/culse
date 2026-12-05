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

    /* Reject > 64KB payload */
    assert(culse_ws_encode_frame(CULSE_WS_OP_BINARY, true, false, payload, CULSE_MAX_FRAME_BYTES + 1U,
                                 wire, sizeof(wire), &wlen) == CULSE_ERR_LIMIT);
}

static void test_http_and_url(void) {
    const char *req_raw =
        "GET /ws/agent?probe=1 HTTP/1.1\r\n"
        "Host: probe.example.com\r\n"
        "User-Agent: culse/0.1.0\r\n"
        "Authorization: Bearer tok_abc_123\r\n"
        "Cookie: theme=green; culse_sid=sess_9981; other=1\r\n"
        "\r\n";

    culse_http_req_t req;
    assert(culse_http_parse_request(req_raw, strlen(req_raw), &req) == 0);
    assert(strcmp(req.method, "GET") == 0);
    assert(strcmp(req.path, "/ws/agent") == 0);
    assert(strcmp(req.query, "probe=1") == 0);
    assert(req.minor_version == 1);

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
}

static void test_config_atomic_roundtrip(void) {
    culse_config_t cfg;
    culse_config_init_defaults(&cfg);

    strcpy(cfg.site_title, "culse-lab");
    cfg.theme = CULSE_THEME_AMBER;
    cfg.globe_default_open = false;
    cfg.geoip_mode = CULSE_GEOIP_MMDB;
    strcpy(cfg.mmdb_path, "/var/lib/culse/GeoLite.mmdb");
    cfg.traffic_warn_pct = 90;
    strcpy(cfg.telegram_chat_id, "-100123456");
    strcpy(cfg.webhook_url, "https://hooks.example/culse");

    cfg.ping_count = 1;
    cfg.pings[0].id = 1;
    strcpy(cfg.pings[0].name, "CU");
    strcpy(cfg.pings[0].host, "210.21.196.6");
    cfg.pings[0].port = 443;
    cfg.pings[0].interval_sec = 30;
    cfg.pings[0].enabled = true;

    cfg.node_count = 2;
    strcpy(cfg.nodes[0].id, "at-vie");
    strcpy(cfg.nodes[0].name, "Netcup VIE\ninjected=bad");
    strcpy(cfg.nodes[0].group, "prod");
    strcpy(cfg.nodes[0].region, "AT");
    cfg.nodes[0].billing_mode = CULSE_BILL_BOTH;
    cfg.nodes[0].traffic_quota_gb = 4096;
    cfg.nodes[0].reset_day = 15;
    strcpy(cfg.nodes[0].price, "EUR 7.50/mo");

    strcpy(cfg.nodes[1].id, "de-fsn");
    strcpy(cfg.nodes[1].name, "Hetzner FSN1");
    strcpy(cfg.nodes[1].group, "prod");
    strcpy(cfg.nodes[1].region, "DE");
    cfg.nodes[1].hidden = true;
    cfg.nodes[1].billing_mode = CULSE_BILL_OUTBOUND;
    cfg.nodes[1].traffic_quota_gb = 20480;
    cfg.nodes[1].reset_day = 1;

    char path[] = "/tmp/culse_test_XXXXXX.ini";
    /* Use mkstemp-safe unique path */
    char tmp_path[128];
    (void)snprintf(tmp_path, sizeof(tmp_path), "/tmp/culse_cfg_%ld.ini", (long)getpid());
    (void)path;

    assert(culse_config_save_atomic(tmp_path, &cfg) == CULSE_OK);

    culse_config_t loaded;
    assert(culse_config_load(tmp_path, &loaded) == CULSE_OK);
    (void)unlink(tmp_path);

    assert(strcmp(loaded.site_title, "culse-lab") == 0);
    assert(loaded.theme == CULSE_THEME_AMBER);
    assert(loaded.globe_default_open == false);
    assert(loaded.geoip_mode == CULSE_GEOIP_MMDB);
    assert(loaded.traffic_warn_pct == 90);
    assert(loaded.ping_count == 1 && strcmp(loaded.pings[0].host, "210.21.196.6") == 0);
    assert(loaded.node_count == 2);
    /* Verify newline injection was stripped */
    assert(strchr(loaded.nodes[0].name, '\n') == NULL);
    assert(loaded.nodes[0].traffic_quota_gb == 4096 && loaded.nodes[0].reset_day == 15);
    assert(loaded.nodes[1].hidden == true && loaded.nodes[1].billing_mode == CULSE_BILL_OUTBOUND);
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
}

int main(void) {
    test_wire_roundtrip_and_fuzz();
    test_ws_rfc6455();
    test_http_and_url();
    test_config_atomic_roundtrip();
    test_tcp_ws_wire_loopback();
    printf("PASS: test_m1 (5 suites: wire+fuzz, ws-rfc6455, http+url, ini-atomic, tcp-loopback)\n");
    return 0;
}
