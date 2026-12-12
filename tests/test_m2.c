#include "culse/agent_client.h"
#include "culse/collector.h"
#include "culse/http.h"
#include "culse/tcping.h"
#include "culse/version.h"
#include "culse/wire.h"
#include "culse/ws.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void test_collector_and_zram_parser(void) {
    /* Pure mm_stat parser test */
    uint64_t orig = 0, compr = 0, mem = 0;
    assert(culse_parse_zram_mm_stat("1027604480  358612992  377487360 0 400000000 0 0 0", &orig, &compr, &mem));
    assert(orig == 1027604480ULL && compr == 358612992ULL && mem == 377487360ULL);
    assert(!culse_parse_zram_mm_stat("malformed", &orig, &compr, &mem));

    /* Live Linux /proc + /sys collection */
    culse_collector_t c;
    culse_collector_init(&c);

    culse_msg_hello_t h;
    assert(culse_collect_hello(&h) == CULSE_OK);
    assert(strcmp(h.agent_ver, CULSE_VERSION) == 0);
    assert(h.cpu_cores >= 1U);
    assert(h.cpu_quota_milli >= 1U);
    assert(h.mem_total_bytes > 0ULL);
    assert(h.disk_total_bytes > 0ULL);
    assert(h.kernel[0] != '\0' && h.arch[0] != '\0');

    culse_msg_metrics_t m1, m2;
    assert(culse_collect_metrics(&c, &m1) == CULSE_OK);
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000L };
    (void)nanosleep(&ts, NULL);
    assert(culse_collect_metrics(&c, &m2) == CULSE_OK);
    assert(m2.mem_total_bytes > 0ULL);
    assert(m2.cpu_permille <= 1000U);
    assert(m2.ts_mono_ms >= m1.ts_mono_ms);
    culse_collector_destroy(&c);
}

static void fake_mkdir(const char *root, const char *rel) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    assert(mkdir(path, 0700) == 0);
}

static void fake_touch(const char *root, const char *rel) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", root, rel);
    FILE *fp = fopen(path, "w");
    assert(fp != NULL);
    fclose(fp);
}

static void test_net_totals_skip_stacked_interfaces(void) {
    char root[] = "/tmp/culse_net_XXXXXX";
    assert(mkdtemp(root) != NULL);
    char sys[512], proc[512];
    snprintf(sys, sizeof(sys), "%s/sys", root);
    snprintf(proc, sizeof(proc), "%s/dev", root);
    fake_mkdir(root, "sys");

    /* Physical: eth0 (bridge port), eth1 (bond member), eth2 (VLAN parent), eth3 has no sysfs entry. */
    static const char *const dirs[] = {
        "sys/eth0", "sys/eth1", "sys/eth2", "sys/lo",
        "sys/br0", "sys/br0/bridge", "sys/br0/brif",
        "sys/bond0", "sys/bond0/bonding",
        "sys/eth2.100",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) fake_mkdir(root, dirs[i]);
    fake_touch(root, "sys/br0/lower_eth0");
    fake_touch(root, "sys/bond0/lower_eth1");
    fake_touch(root, "sys/eth2.100/lower_eth2");

    FILE *fp = fopen(proc, "w");
    assert(fp != NULL);
    fputs("Inter-|   Receive                                                |  Transmit\n"
          " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
          "    lo: 9999 1 0 0 0 0 0 0 9999 1 0 0 0 0 0 0\n"
          "  eth0: 1000 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
          "  eth1: 2000 1 0 0 0 0 0 0 200 1 0 0 0 0 0 0\n"
          "  eth2: 4000 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
          "  eth3: 8000 1 0 0 0 0 0 0 800 1 0 0 0 0 0 0\n"
          "   br0: 1000 1 0 0 0 0 0 0 100 1 0 0 0 0 0 0\n"
          " bond0: 2000 1 0 0 0 0 0 0 200 1 0 0 0 0 0 0\n"
          "eth2.100: 4000 1 0 0 0 0 0 0 400 1 0 0 0 0 0 0\n"
          " veth12: 77 1 0 0 0 0 0 0 77 1 0 0 0 0 0 0\n"
          "  tap7i0: 55 1 0 0 0 0 0 0 55 1 0 0 0 0 0 0\n", fp);
    fclose(fp);

    uint64_t rx = 0, tx = 0, h = 0;
    assert(culse_net_totals_from(proc, sys, &rx, &tx, &h) == CULSE_OK);
    /* eth0 + eth1 + eth2 + eth3 only: bridge, bond and VLAN are stacked on them */
    assert(rx == 15000ULL && tx == 1500ULL && h != 0ULL);
    assert(culse_net_totals_from("/nonexistent/dev", sys, &rx, &tx, &h) == CULSE_ERR_IO);

    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    assert(system(cmd) == 0);
}

static void test_cleartext_hub_url_warning(void) {
    assert(culse_agent_url_is_cleartext_remote("ws://hub.example.com/ws/agent"));
    assert(culse_agent_url_is_cleartext_remote("ws://203.0.113.9:28080/ws/agent"));
    assert(culse_agent_url_is_cleartext_remote("ws://[2001:db8::1]/ws/agent"));
    assert(!culse_agent_url_is_cleartext_remote("wss://hub.example.com/ws/agent"));
    assert(!culse_agent_url_is_cleartext_remote("ws://127.0.0.1:28080/ws/agent"));
    assert(!culse_agent_url_is_cleartext_remote("ws://localhost/ws/agent"));
    assert(!culse_agent_url_is_cleartext_remote("ws://[::1]:8080/ws/agent"));
    assert(!culse_agent_url_is_cleartext_remote("not a url"));
    assert(!culse_agent_url_is_cleartext_remote(NULL));
}

static void test_tcping_loopback(void) {
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(srv >= 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(srv, 4) == 0);

    socklen_t alen = sizeof(addr);
    assert(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0);
    uint16_t open_port = ntohs(addr.sin_port);

    uint32_t rtt_us = 0;
    assert(culse_tcping_probe("127.0.0.1", open_port, 1000U, &rtt_us) == true);
    assert(rtt_us < 500000U);

    close(srv);

    /* Hold a bound-but-not-listening port so kernel guarantees RST (and cannot TCP self-connect) */
    int closed_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(closed_fd >= 0);
    struct sockaddr_in caddr;
    memset(&caddr, 0, sizeof(caddr));
    caddr.sin_family = AF_INET;
    caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    caddr.sin_port = 0;
    assert(bind(closed_fd, (struct sockaddr *)&caddr, sizeof(caddr)) == 0);
    socklen_t clen = sizeof(caddr);
    assert(getsockname(closed_fd, (struct sockaddr *)&caddr, &clen) == 0);
    uint16_t closed_port = ntohs(caddr.sin_port);

    assert(culse_tcping_probe("127.0.0.1", closed_port, 500U, &rtt_us) == false);
    close(closed_fd);
}

/* End-to-end Mock Hub thread validating real culse_agent_run_session() */
typedef struct {
    int      hub_listen_fd;
    uint16_t ping_target_port;
    bool     saw_hello;
    bool     saw_metrics;
    bool     saw_ping_ok;
    bool     saw_pong;
    bool     auth_and_ua_ok;
} mock_hub_ctx_t;

static void send_server_ws(int fd, uint8_t opcode, const uint8_t *pl, size_t plen) {
    uint8_t frame[512];
    size_t flen = 0;
    assert(culse_ws_encode_frame(opcode, true, false, pl, plen, frame, sizeof(frame), &flen) == CULSE_OK);
    size_t off = 0;
    while (off < flen) {
        ssize_t n = send(fd, frame + off, flen - off, MSG_NOSIGNAL);
        assert(n > 0);
        off += (size_t)n;
    }
}

static void *mock_hub_thread(void *arg) {
    mock_hub_ctx_t *ctx = (mock_hub_ctx_t *)arg;
    int cli = accept(ctx->hub_listen_fd, NULL, NULL);
    assert(cli >= 0);

    char rbuf[4096];
    size_t rlen = 0;
    culse_http_req_t req;
    while (rlen < sizeof(rbuf)) {
        ssize_t n = recv(cli, rbuf + rlen, sizeof(rbuf) - rlen, 0);
        assert(n > 0);
        rlen += (size_t)n;
        if (culse_http_parse_request(rbuf, rlen, &req) == 0) break;
    }

    const char *ua = NULL, *wskey = NULL;
    size_t ualen = 0, wskeylen = 0;
    char tok[64];
    bool ok_ua = culse_http_header_get(req.headers, req.num_headers, "User-Agent", &ua, &ualen) &&
                 ualen == strlen(CULSE_USER_AGENT) && memcmp(ua, CULSE_USER_AGENT, ualen) == 0;
    bool ok_tok = culse_http_bearer_token(req.headers, req.num_headers, tok, sizeof(tok)) &&
                  strcmp(tok, "culse_m2_secret_token") == 0;
    bool ok_key = culse_http_header_get(req.headers, req.num_headers, "Sec-WebSocket-Key", &wskey, &wskeylen);
    ctx->auth_and_ua_ok = ok_ua && ok_tok && ok_key;
    assert(ctx->auth_and_ua_ok);

    char key_z[64];
    assert(wskeylen < sizeof(key_z));
    memcpy(key_z, wskey, wskeylen);
    key_z[wskeylen] = '\0';

    char accept_key[CULSE_WS_ACCEPT_B64_LEN + 1U];
    assert(culse_ws_accept_key(key_z, accept_key, sizeof(accept_key)) == CULSE_OK);

    char resp[512];
    int rn = snprintf(resp, sizeof(resp),
                      "HTTP/1.1 101 Switching Protocols\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n",
                      accept_key);
    assert(send(cli, resp, (size_t)rn, MSG_NOSIGNAL) == rn);

    /* Push ACK (fast 500ms interval) + read-only PING_CONFIG + WS PING */
    uint8_t pl[256];
    size_t plen = 0;
    culse_msg_ack_t ack = { .status = 0, .report_interval_ms = 500U, .ping_keepalive_ms = 10000U, .server_utc_sec = culse_now_utc_sec() };
    assert(culse_wire_encode_ack(1U, &ack, pl, sizeof(pl), &plen) == CULSE_OK);
    send_server_ws(cli, CULSE_WS_OP_BINARY, pl, plen);

    culse_msg_ping_config_t pcfg;
    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.count = 1;
    pcfg.items[0].target_id = 42;
    pcfg.items[0].port = ctx->ping_target_port;
    pcfg.items[0].interval_sec = 30;
    strcpy(pcfg.items[0].host, "127.0.0.1");
    assert(culse_wire_encode_ping_config(2U, &pcfg, pl, sizeof(pl), &plen) == CULSE_OK);
    send_server_ws(cli, CULSE_WS_OP_BINARY, pl, plen);

    const uint8_t ping_body[4] = { 'p', 'i', 'n', 'g' };
    send_server_ws(cli, CULSE_WS_OP_PING, ping_body, sizeof(ping_body));

    uint8_t wsbuf[8192];
    size_t wslen = 0;
    while (!(ctx->saw_hello && ctx->saw_metrics && ctx->saw_ping_ok && ctx->saw_pong)) {
        ssize_t n = recv(cli, wsbuf + wslen, sizeof(wsbuf) - wslen, 0);
        if (n <= 0) break;
        wslen += (size_t)n;

        while (wslen > 0U) {
            culse_ws_frame_t wf;
            culse_ws_dec_status_t st = culse_ws_decode_frame(wsbuf, wslen, true, &wf);
            if (st == CULSE_WS_DEC_NEED_MORE) break;
            assert(st == CULSE_WS_DEC_OK);
            culse_ws_unmask(wsbuf + wf.header_len, wf.payload_len, wf.mask_key);

            if (wf.opcode == CULSE_WS_OP_PONG) {
                assert(wf.payload_len == 4U && memcmp(wsbuf + wf.header_len, ping_body, 4U) == 0);
                ctx->saw_pong = true;
            } else if (wf.opcode == CULSE_WS_OP_BINARY) {
                culse_wire_hdr_t hdr;
                assert(culse_wire_peek_header(wsbuf + wf.header_len, wf.payload_len, &hdr) == CULSE_OK);
                if (hdr.type == CULSE_MSG_HELLO) {
                    culse_msg_hello_t h;
                    assert(culse_wire_decode_hello(wsbuf + wf.header_len, wf.payload_len, &hdr, &h) == CULSE_OK);
                    assert(h.cpu_cores >= 1U);
                    ctx->saw_hello = true;
                } else if (hdr.type == CULSE_MSG_METRICS) {
                    culse_msg_metrics_t m;
                    assert(culse_wire_decode_metrics(wsbuf + wf.header_len, wf.payload_len, &hdr, &m) == CULSE_OK);
                    assert(m.mem_total_bytes > 0ULL);
                    ctx->saw_metrics = true;
                } else if (hdr.type == CULSE_MSG_PING_RESULT) {
                    culse_msg_ping_result_t pr;
                    assert(culse_wire_decode_ping_result(wsbuf + wf.header_len, wf.payload_len, &hdr, &pr) == CULSE_OK);
                    assert(pr.count == 1 && pr.items[0].target_id == 42 && pr.items[0].ok == 1);
                    ctx->saw_ping_ok = true;
                }
            }

            size_t rem = wslen - wf.frame_len;
            if (rem > 0U) memmove(wsbuf, wsbuf + wf.frame_len, rem);
            wslen = rem;
        }
    }

    send_server_ws(cli, CULSE_WS_OP_CLOSE, NULL, 0U);
    close(cli);
    return NULL;
}

static void test_agent_e2e_session(void) {
    /* Listener 1: Mock Hub */
    int hub_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(hub_fd >= 0);
    struct sockaddr_in haddr;
    memset(&haddr, 0, sizeof(haddr));
    haddr.sin_family = AF_INET;
    haddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(hub_fd, (struct sockaddr *)&haddr, sizeof(haddr)) == 0);
    assert(listen(hub_fd, 4) == 0);
    socklen_t hlen = sizeof(haddr);
    assert(getsockname(hub_fd, (struct sockaddr *)&haddr, &hlen) == 0);
    uint16_t hub_port = ntohs(haddr.sin_port);

    /* Listener 2: Local TCPing target */
    int ping_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(ping_fd >= 0);
    struct sockaddr_in paddr;
    memset(&paddr, 0, sizeof(paddr));
    paddr.sin_family = AF_INET;
    paddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(ping_fd, (struct sockaddr *)&paddr, sizeof(paddr)) == 0);
    assert(listen(ping_fd, 4) == 0);
    socklen_t plen = sizeof(paddr);
    assert(getsockname(ping_fd, (struct sockaddr *)&paddr, &plen) == 0);
    uint16_t ping_port = ntohs(paddr.sin_port);

    mock_hub_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.hub_listen_fd = hub_fd;
    ctx.ping_target_port = ping_port;

    pthread_t th;
    assert(pthread_create(&th, NULL, mock_hub_thread, &ctx) == 0);

    char url[128];
    (void)snprintf(url, sizeof(url), "ws://127.0.0.1:%u/ws/agent", hub_port);
    volatile sig_atomic_t stop = 0;
    culse_agent_opts_t opts = {
        .hub_url = url,
        .token = "culse_m2_secret_token",
        .report_interval_ms = 500U,
        .keepalive_ms = 10000U,
        .connect_timeout_ms = 3000U
    };
    assert(culse_agent_run_session(&opts, &stop) == CULSE_OK);
    assert(pthread_join(th, NULL) == 0);

    assert(ctx.auth_and_ua_ok);
    assert(ctx.saw_hello);
    assert(ctx.saw_metrics);
    assert(ctx.saw_ping_ok);
    assert(ctx.saw_pong);

    close(ping_fd);
    close(hub_fd);
}

int main(void) {
    test_collector_and_zram_parser();
    test_net_totals_skip_stacked_interfaces();
    test_cleartext_hub_url_warning();
    test_tcping_loopback();
    test_agent_e2e_session();
    printf("PASS: test_m2 (5 suites: proc+zram+netlink, net-stacked-ifaces, cleartext-url-warning, tcping, agent-hub-e2e)\n");
    return 0;
}
