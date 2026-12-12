#include "culse/agent_client.h"
#include "culse/collector.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/tcping.h"
#include "culse/version.h"
#include "culse/wire.h"
#include "culse/ws.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

typedef enum {
    AGENT_ST_CONNECTING = 0,
    AGENT_ST_WS_UPGRADE,
    AGENT_ST_AWAIT_ACK,
    AGENT_ST_STREAMING,
    AGENT_ST_CLOSING
} agent_session_state_t;

static bool host_is_loopback(const char *host) {
    if (host == NULL || host[0] == '\0') return false;
    if (strcmp(host, "localhost") == 0) return true;
    struct in_addr a4;
    if (inet_pton(AF_INET, host, &a4) == 1) {
        return (ntohl(a4.s_addr) >> 24U) == 127U;
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&a6);
    }
    return false;
}

/*
 * Discover public egress IPv4 for 1:1 NAT hosts (e.g. OCI/AWS VPC VMs whose NIC only holds 10.x)
 * by issuing one authenticated AF_INET GET /api/agent/ip to the same Hub — zero external APIs.
 */
static void probe_public_ipv4(const culse_url_t *u, const char *token, char out[16]) {
    out[0] = '\0';
    if (u == NULL || token == NULL || token[0] == '\0') return;
    if (host_is_loopback(u->host)) return;

    culse_conn_t *conn = NULL;
    if (culse_conn_connect_family(u->host, u->port, u->is_tls, 1000U, AF_INET, &conn) != CULSE_OK) {
        return;
    }

    char host_hdr[160];
    if (!culse_http_format_host(u->host, u->port, u->is_tls, host_hdr, sizeof(host_hdr))) {
        culse_conn_close(conn);
        return;
    }

    char req[768];
    int n = snprintf(req, sizeof(req),
                     "GET /api/agent/ip HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "User-Agent: %s\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Connection: close\r\n\r\n",
                     host_hdr, CULSE_USER_AGENT, token);
    culse_err_t err = (n > 0 && (size_t)n < sizeof(req))
        ? culse_conn_write_all(conn, (const uint8_t *)req, (size_t)n)
        : CULSE_ERR_LIMIT;
    culse_wipe(req, sizeof(req));

    if (err == CULSE_OK) {
        uint8_t rbuf[4096];
        size_t rlen = 0;
        while (rlen + 1U < sizeof(rbuf)) {
            ssize_t got = culse_conn_read(conn, rbuf + rlen, sizeof(rbuf) - 1U - rlen);
            if (got <= 0) break;
            rlen += (size_t)got;
        }
        rbuf[rlen] = '\0';
        culse_http_resp_t resp;
        if (culse_http_parse_response((const char *)rbuf, rlen, &resp) == CULSE_HTTP_OK &&
            resp.status_code == 200) {
            const char *body = (const char *)rbuf + resp.head_len;
            const char *p = strstr(body, "\"ip\":\"");
            if (p != NULL) {
                p += 6;
                const char *q = strchr(p, '"');
                if (q != NULL && (size_t)(q - p) > 0U && (size_t)(q - p) < 16U) {
                    char cand[16];
                    memcpy(cand, p, (size_t)(q - p));
                    cand[q - p] = '\0';
                    if (culse_ipv4_str_is_public(cand)) {
                        memcpy(out, cand, (size_t)(q - p) + 1U);
                    }
                }
            }
        }
    }
    culse_conn_close(conn);
}

#define AGENT_WS_STACK_PAYLOAD 2048U

static culse_err_t send_ws_frame(culse_conn_t *conn, uint8_t opcode,
                                 const uint8_t *payload, size_t payload_len) {
    uint8_t stack_frame[CULSE_WS_MAX_HDR_BYTES + AGENT_WS_STACK_PAYLOAD];
    uint8_t *buf = stack_frame;
    size_t cap = sizeof(stack_frame);
    bool heap = false;

    if (payload_len > AGENT_WS_STACK_PAYLOAD) {
        if (payload_len > CULSE_MAX_FRAME_BYTES) return CULSE_ERR_LIMIT;
        cap = CULSE_WS_MAX_HDR_BYTES + payload_len;
        buf = malloc(cap);
        if (buf == NULL) return CULSE_ERR_NOMEM;
        heap = true;
    }

    size_t flen = 0;
    culse_err_t err = culse_ws_encode_frame(opcode, true, true, payload, payload_len,
                                            buf, cap, &flen);
    if (err == CULSE_OK) {
        err = culse_conn_write_all(conn, buf, flen);
    }
    if (heap) free(buf);
    return err;
}

static culse_err_t ws_handshake(culse_conn_t *conn, const culse_url_t *u, const char *token,
                                uint8_t *extra_buf, size_t extra_cap, size_t *extra_len) {
    char ckey[CULSE_WS_KEY_B64_LEN + 1U];
    char expected_accept[CULSE_WS_ACCEPT_B64_LEN + 1U];
    culse_err_t err = culse_ws_make_client_key(ckey, sizeof(ckey));
    if (err != CULSE_OK) return err;
    err = culse_ws_accept_key(ckey, expected_accept, sizeof(expected_accept));
    if (err != CULSE_OK) return err;

    char host_hdr[160];
    if (!culse_http_format_host(u->host, u->port, u->is_tls, host_hdr, sizeof(host_hdr))) {
        return CULSE_ERR_INVAL;
    }

    char req[1024];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "User-Agent: %s\r\n"
                     "Authorization: Bearer %s\r\n"
                     "\r\n",
                     u->path, host_hdr, ckey, CULSE_USER_AGENT, token);
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        culse_wipe(req, sizeof(req));
        return CULSE_ERR_LIMIT;
    }

    err = culse_conn_write_all(conn, (const uint8_t *)req, (size_t)n);
    culse_wipe(req, sizeof(req));
    if (err != CULSE_OK) return err;

    uint8_t rbuf[CULSE_HTTP_MAX_HEAD_BYTES];
    size_t rlen = 0;
    culse_http_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    bool got_head = false;

    while (rlen < sizeof(rbuf)) {
        ssize_t got = culse_conn_read(conn, rbuf + rlen, sizeof(rbuf) - rlen);
        if (got <= 0) return CULSE_ERR_IO;
        rlen += (size_t)got;

        culse_http_parse_status_t pr = culse_http_parse_response((const char *)rbuf, rlen, &resp);
        if (pr == CULSE_HTTP_ERR) return CULSE_ERR_PROTO;
        if (pr == CULSE_HTTP_OK) { got_head = true; break; }
    }
    if (!got_head) {
        CULSE_LOGE("agent", "websocket upgrade response head too large");
        return CULSE_ERR_PROTO;
    }

    if (resp.status_code == 401 || resp.status_code == 403) {
        CULSE_LOGE("agent", "hub rejected authentication (HTTP %d)", resp.status_code);
        return CULSE_ERR_AUTH;
    }
    if (resp.status_code != 101) {
        CULSE_LOGE("agent", "unexpected websocket upgrade HTTP status %d", resp.status_code);
        return CULSE_ERR_PROTO;
    }

    const char *acc = NULL;
    size_t acc_len = 0;
    if (!culse_http_header_get(resp.headers, resp.num_headers, "Sec-WebSocket-Accept", &acc, &acc_len) ||
        acc_len != strlen(expected_accept) ||
        memcmp(acc, expected_accept, acc_len) != 0) {
        CULSE_LOGE("agent", "invalid Sec-WebSocket-Accept header");
        return CULSE_ERR_PROTO;
    }

    size_t rem = rlen - resp.head_len;
    if (rem > extra_cap) return CULSE_ERR_LIMIT;
    if (rem > 0U) {
        memcpy(extra_buf, rbuf + resp.head_len, rem);
    }
    *extra_len = rem;
    return CULSE_OK;
}

static culse_err_t handle_hub_binary(const uint8_t *payload, size_t len,
                                     agent_session_state_t *session_state,
                                     uint32_t *report_interval_ms,
                                     uint32_t *keepalive_ms,
                                     culse_tcping_worker_t *tcping_w,
                                     culse_tcping_sched_t *tcping_fallback) {
    culse_wire_hdr_t hdr;
    if (culse_wire_peek_header(payload, len, &hdr) != CULSE_OK) {
        return CULSE_ERR_PROTO;
    }

    if (hdr.type == CULSE_MSG_ACK) {
        culse_msg_ack_t ack;
        if (culse_wire_decode_ack(payload, len, &hdr, &ack) != CULSE_OK) {
            return CULSE_ERR_PROTO;
        }
        if (ack.status != 0U) {
            CULSE_LOGE("agent", "hub ACK error status=%u", ack.status);
            return CULSE_ERR_AUTH;
        }
        if (ack.report_interval_ms >= 500U && ack.report_interval_ms <= 60000U) {
            *report_interval_ms = ack.report_interval_ms;
        }
        if (ack.ping_keepalive_ms >= 5000U && ack.ping_keepalive_ms <= 120000U) {
            *keepalive_ms = ack.ping_keepalive_ms;
        }
        if (*session_state == AGENT_ST_AWAIT_ACK) {
            *session_state = AGENT_ST_STREAMING;
        }
        CULSE_LOGI("agent", "session ACK (report=%ums, keepalive=%ums)",
                   *report_interval_ms, *keepalive_ms);
        return CULSE_OK;
    }

    if (hdr.type == CULSE_MSG_PING_CONFIG) {
        culse_msg_ping_config_t pcfg;
        if (culse_wire_decode_ping_config(payload, len, &hdr, &pcfg) != CULSE_OK) {
            return CULSE_ERR_PROTO;
        }
        /* Lazy-start TCPing worker thread only when at least 1 target is configured. */
        if (tcping_w != NULL && !tcping_w->initialized && pcfg.count > 0U) {
            (void)culse_tcping_worker_start(tcping_w);
        }
        if (tcping_w != NULL && tcping_w->initialized) {
            culse_tcping_worker_set_config(tcping_w, &pcfg);
        } else if (tcping_fallback != NULL) {
            culse_tcping_update_config(tcping_fallback, &pcfg);
        }
        CULSE_LOGI("agent", "updated read-only TCPing config (%u target(s))", pcfg.count);
        return CULSE_OK;
    }

    /* Strictly reject/ignore any unknown Hub->Agent message type */
    CULSE_LOGW("agent", "ignoring unsupported Hub->Agent message type 0x%02x", hdr.type);
    return CULSE_OK;
}

culse_err_t culse_agent_run_session(const culse_agent_opts_t *opts,
                                    volatile sig_atomic_t *stop_flag) {
    if (opts == NULL || opts->hub_url == NULL || opts->token == NULL || opts->token[0] == '\0') {
        return CULSE_ERR_INVAL;
    }

    culse_url_t url;
    culse_err_t err = culse_url_parse(opts->hub_url, &url);
    if (err != CULSE_OK) {
        CULSE_LOGE("agent", "invalid hub URL: %s", opts->hub_url);
        return err;
    }
    if (strcmp(url.scheme, "ws") != 0 && strcmp(url.scheme, "wss") != 0) {
        CULSE_LOGE("agent", "hub URL must use ws:// or wss://");
        return CULSE_ERR_INVAL;
    }

    uint32_t connect_timeout = opts->connect_timeout_ms ? opts->connect_timeout_ms : 10000U;
    uint32_t report_interval = opts->report_interval_ms ? opts->report_interval_ms : 2000U;
    uint32_t keepalive_ms    = opts->keepalive_ms ? opts->keepalive_ms : 25000U;

    agent_session_state_t state = AGENT_ST_CONNECTING;
    culse_conn_t *conn = NULL;
    err = culse_conn_connect(url.host, url.port, url.is_tls, connect_timeout, &conn);
    if (err != CULSE_OK) {
        CULSE_LOGW("agent", "connect failed to %s:%u (err=%d)", url.host, url.port, (int)err);
        return err;
    }

    state = AGENT_ST_WS_UPGRADE;
    /* Hub->Agent frames are strictly ACK (25B) and PING_CONFIG (<= 1.1KiB): 8 KiB rxbuf saves ~58 KiB RSS. */
    size_t rxcap = 8192U;
    uint8_t *rxbuf = malloc(rxcap);
    if (rxbuf == NULL) {
        culse_conn_close(conn);
        return CULSE_ERR_NOMEM;
    }
    size_t rxlen = 0;

    err = ws_handshake(conn, &url, opts->token, rxbuf, rxcap, &rxlen);
    if (err != CULSE_OK) {
        free(rxbuf);
        culse_conn_close(conn);
        return err;
    }

    CULSE_LOGI("agent", "connected to %s://%s:%u%s (ua=%s)",
               url.scheme, url.host, url.port, url.path, CULSE_USER_AGENT);

    culse_collector_t collector;
    culse_collector_init(&collector);
    culse_tcping_sched_t tcping_fallback;
    culse_tcping_init(&tcping_fallback);
    culse_tcping_worker_t tcping_w;
    memset(&tcping_w, 0, sizeof(tcping_w));

    uint32_t seq = 1U;
    uint8_t wbuf[2048];
    size_t wlen = 0;

    /* Prime CPU/Net differential baselines, then send HELLO */
    culse_msg_metrics_t warmup;
    (void)culse_collect_metrics(&collector, &warmup);

    culse_msg_hello_t hello;
    (void)culse_collect_hello(&hello);
    if (!culse_ipv4_str_is_public(hello.ipv4)) {
        char pub4[16];
        probe_public_ipv4(&url, opts->token, pub4);
        if (pub4[0] != '\0') {
            memcpy(hello.ipv4, pub4, sizeof(hello.ipv4));
        }
    }
    err = culse_wire_encode_hello(seq++, &hello, wbuf, sizeof(wbuf), &wlen);
    if (err == CULSE_OK) {
        err = send_ws_frame(conn, CULSE_WS_OP_BINARY, wbuf, wlen);
    }
    state = AGENT_ST_AWAIT_ACK;

    uint64_t now = culse_now_mono_ms();
    uint64_t next_metrics_ms = now + report_interval;
    uint64_t next_ping_ms = now + keepalive_ms;
    uint64_t last_rx_ms = now;

    int fd = culse_conn_fd(conn);

    while (err == CULSE_OK && state != AGENT_ST_CLOSING && (stop_flag == NULL || *stop_flag == 0)) {
        /* First process any already-buffered frames */
        while (rxlen > 0U && err == CULSE_OK && state != AGENT_ST_CLOSING) {
            culse_ws_frame_t wf;
            culse_ws_dec_status_t st = culse_ws_decode_frame(rxbuf, rxlen, false, &wf);
            if (st == CULSE_WS_DEC_NEED_MORE) break;
            if (st == CULSE_WS_DEC_ERR || !wf.fin || wf.opcode == CULSE_WS_OP_CONT) {
                err = CULSE_ERR_PROTO;
                break;
            }
            last_rx_ms = culse_now_mono_ms();
            const uint8_t *pl = rxbuf + wf.header_len;

            if (wf.opcode == CULSE_WS_OP_BINARY) {
                err = handle_hub_binary(pl, wf.payload_len, &state, &report_interval, &keepalive_ms,
                                        &tcping_w, &tcping_fallback);
            } else if (wf.opcode == CULSE_WS_OP_PING) {
                err = send_ws_frame(conn, CULSE_WS_OP_PONG, pl, wf.payload_len);
            } else if (wf.opcode == CULSE_WS_OP_CLOSE) {
                (void)send_ws_frame(conn, CULSE_WS_OP_CLOSE, NULL, 0U);
                state = AGENT_ST_CLOSING;
            }

            size_t rem = rxlen - wf.frame_len;
            if (rem > 0U) {
                memmove(rxbuf, rxbuf + wf.frame_len, rem);
            }
            rxlen = rem;
        }
        if (state == AGENT_ST_CLOSING || err != CULSE_OK) break;

        now = culse_now_mono_ms();
        if (now - last_rx_ms > (uint64_t)keepalive_ms * 3ULL + 5000ULL) {
            CULSE_LOGW("agent", "hub keepalive timeout; reconnecting");
            err = CULSE_ERR_IO;
            break;
        }

        if (now >= next_metrics_ms) {
            culse_msg_metrics_t metrics;
            (void)culse_collect_metrics(&collector, &metrics);
            err = culse_wire_encode_metrics(seq++, &metrics, wbuf, sizeof(wbuf), &wlen);
            if (err == CULSE_OK) {
                err = send_ws_frame(conn, CULSE_WS_OP_BINARY, wbuf, wlen);
            }
            next_metrics_ms = culse_now_mono_ms() + report_interval;
            if (err != CULSE_OK) break;
        }

        culse_msg_ping_result_t pres;
        bool got_ping = tcping_w.initialized
            ? culse_tcping_worker_take(&tcping_w, &pres)
            : culse_tcping_tick(&tcping_fallback, culse_now_mono_ms(), &pres);
        if (got_ping) {
            err = culse_wire_encode_ping_result(seq++, &pres, wbuf, sizeof(wbuf), &wlen);
            if (err == CULSE_OK) {
                err = send_ws_frame(conn, CULSE_WS_OP_BINARY, wbuf, wlen);
            }
            if (err != CULSE_OK) break;
        }

        now = culse_now_mono_ms();
        if (now >= next_ping_ms) {
            err = send_ws_frame(conn, CULSE_WS_OP_PING, NULL, 0U);
            next_ping_ms = now + keepalive_ms;
            if (err != CULSE_OK) break;
        }

        /* Drain already-decrypted TLS bytes before sleeping in poll() until next exact deadline */
        bool need_read = (culse_conn_pending(conn) > 0U);
        if (!need_read) {
            uint64_t next_due = (next_metrics_ms < next_ping_ms) ? next_metrics_ms : next_ping_ms;
            uint64_t sleep_ms = (next_due > now) ? (next_due - now) : 0ULL;
            uint64_t cap_ms = tcping_w.initialized ? 400ULL : 2000ULL;
            if (sleep_ms > cap_ms) sleep_ms = cap_ms;
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, (int)sleep_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                err = CULSE_ERR_IO;
                break;
            }
            if (pr > 0) {
                if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
                    err = CULSE_ERR_IO;
                    break;
                }
                if ((pfd.revents & POLLIN) != 0) {
                    need_read = true;
                }
            }
        }
        if (need_read) {
            if (rxlen >= rxcap) {
                err = CULSE_ERR_LIMIT;
                break;
            }
            errno = 0;
            ssize_t got = culse_conn_read(conn, rxbuf + rxlen, rxcap - rxlen);
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            }
            if (got <= 0) {
                err = CULSE_ERR_IO;
                break;
            }
            rxlen += (size_t)got;
        }
    }

    if (stop_flag != NULL && *stop_flag != 0) {
        (void)send_ws_frame(conn, CULSE_WS_OP_CLOSE, NULL, 0U);
    }
    if (tcping_w.initialized) {
        culse_tcping_worker_stop(&tcping_w);
    }
    culse_collector_destroy(&collector);

    free(rxbuf);
    culse_conn_close(conn);
    return err;
}

static void sleep_interruptible_ms(uint32_t ms, volatile sig_atomic_t *stop_flag) {
    uint64_t end = culse_now_mono_ms() + ms;
    while (stop_flag == NULL || *stop_flag == 0) {
        uint64_t now = culse_now_mono_ms();
        if (now >= end) break;
        uint64_t step = (end - now > 200ULL) ? 200ULL : (end - now);
        struct timespec ts = {
            .tv_sec = (time_t)(step / 1000ULL),
            .tv_nsec = (long)((step % 1000ULL) * 1000000ULL)
        };
        (void)nanosleep(&ts, NULL);
    }
}

bool culse_agent_url_is_cleartext_remote(const char *hub_url) {
    culse_url_t url;
    if (hub_url == NULL || culse_url_parse(hub_url, &url) != CULSE_OK) return false;
    if (url.is_tls) return false;
    return !host_is_loopback(url.host);
}

void culse_agent_run_forever(const culse_agent_opts_t *opts,
                             volatile sig_atomic_t *stop_flag) {
    if (opts != NULL && culse_agent_url_is_cleartext_remote(opts->hub_url)) {
        CULSE_LOGW("agent", "hub URL uses ws:// to a non-loopback host: the node token is sent "
                            "unencrypted; use wss:// behind a TLS reverse proxy");
    }
    uint32_t backoff_ms = 1000U;
    const uint32_t max_backoff_ms = 60000U;

    while (stop_flag == NULL || *stop_flag == 0) {
        uint64_t t0 = culse_now_mono_ms();
        culse_err_t err = culse_agent_run_session(opts, stop_flag);
        uint64_t lived_ms = culse_now_mono_ms() - t0;

        if (stop_flag != NULL && *stop_flag != 0) break;

        if (lived_ms >= 30000ULL) {
            backoff_ms = 1000U;
        }
        uint8_t rbyte = 0;
        (void)culse_random_bytes(&rbyte, 1U);
        uint32_t jitter = (uint32_t)((backoff_ms / 4U) * rbyte / 255U);
        uint32_t wait_ms = backoff_ms + jitter;

        CULSE_LOGW("agent", "disconnected (err=%d); retrying in %ums", (int)err, wait_ms);
        sleep_interruptible_ms(wait_ms, stop_flag);

        backoff_ms = (backoff_ms < max_backoff_ms / 2U) ? (backoff_ms * 2U) : max_backoff_ms;
    }
}
