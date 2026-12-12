#include "culse/wire.h"

#include <string.h>

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   pos;
} wire_writer_t;

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         pos;
} wire_reader_t;

static culse_err_t w_u8(wire_writer_t *w, uint8_t v) {
    if (w->pos + 1U > w->cap) return CULSE_ERR_LIMIT;
    w->buf[w->pos++] = v;
    return CULSE_OK;
}

static culse_err_t w_u16(wire_writer_t *w, uint16_t v) {
    if (w->pos + 2U > w->cap) return CULSE_ERR_LIMIT;
    w->buf[w->pos++] = (uint8_t)(v >> 8U);
    w->buf[w->pos++] = (uint8_t)(v & 0xFFU);
    return CULSE_OK;
}

static culse_err_t w_u32(wire_writer_t *w, uint32_t v) {
    if (w->pos + 4U > w->cap) return CULSE_ERR_LIMIT;
    w->buf[w->pos++] = (uint8_t)(v >> 24U);
    w->buf[w->pos++] = (uint8_t)((v >> 16U) & 0xFFU);
    w->buf[w->pos++] = (uint8_t)((v >> 8U) & 0xFFU);
    w->buf[w->pos++] = (uint8_t)(v & 0xFFU);
    return CULSE_OK;
}

static culse_err_t w_u64(wire_writer_t *w, uint64_t v) {
    if (w->pos + 8U > w->cap) return CULSE_ERR_LIMIT;
    for (int i = 7; i >= 0; i--) {
        w->buf[w->pos++] = (uint8_t)((v >> (unsigned)(i * 8)) & 0xFFU);
    }
    return CULSE_OK;
}

/*
 * Writes at most max_field - 1 bytes of s. Only well-formed UTF-8 goes on the wire: a byte that is
 * not part of a character is dropped, and a character that does not fit ends the string.
 */
static culse_err_t w_str(wire_writer_t *w, const char *s, size_t max_field) {
    if (max_field == 0U || max_field - 1U > 255U || w->pos + 1U > w->cap) {
        return CULSE_ERR_LIMIT;
    }
    size_t limit = max_field - 1U;
    size_t len_pos = w->pos++;
    size_t n = 0;
    for (size_t i = 0; i < limit && s[i] != '\0';) {
        size_t k = culse_utf8_seq_len(s + i, limit - i);
        if (k == 0U) {
            i++;
            continue;
        }
        if (w->pos + k > w->cap) return CULSE_ERR_LIMIT;
        memcpy(w->buf + w->pos, s + i, k);
        w->pos += k;
        n += k;
        i += k;
    }
    w->buf[len_pos] = (uint8_t)n;
    return CULSE_OK;
}

static culse_err_t w_hdr(wire_writer_t *w, culse_msg_type_t type, uint32_t seq) {
    culse_err_t err = w_u8(w, (uint8_t)CULSE_WIRE_VERSION);
    if (err != CULSE_OK) return err;
    err = w_u8(w, (uint8_t)type);
    if (err != CULSE_OK) return err;
    err = w_u16(w, 0U);
    if (err != CULSE_OK) return err;
    return w_u32(w, seq);
}

static culse_err_t r_u8(wire_reader_t *r, uint8_t *out) {
    if (r->pos + 1U > r->len) return CULSE_ERR_PROTO;
    *out = r->buf[r->pos++];
    return CULSE_OK;
}

static culse_err_t r_u16(wire_reader_t *r, uint16_t *out) {
    if (r->pos + 2U > r->len) return CULSE_ERR_PROTO;
    *out = (uint16_t)(((uint16_t)r->buf[r->pos] << 8U) | r->buf[r->pos + 1U]);
    r->pos += 2U;
    return CULSE_OK;
}

static culse_err_t r_u32(wire_reader_t *r, uint32_t *out) {
    if (r->pos + 4U > r->len) return CULSE_ERR_PROTO;
    *out = ((uint32_t)r->buf[r->pos] << 24U) |
           ((uint32_t)r->buf[r->pos + 1U] << 16U) |
           ((uint32_t)r->buf[r->pos + 2U] << 8U) |
           (uint32_t)r->buf[r->pos + 3U];
    r->pos += 4U;
    return CULSE_OK;
}

static culse_err_t r_u64(wire_reader_t *r, uint64_t *out) {
    if (r->pos + 8U > r->len) return CULSE_ERR_PROTO;
    uint64_t v = 0;
    for (size_t i = 0; i < 8U; i++) {
        v = (v << 8U) | (uint64_t)r->buf[r->pos++];
    }
    *out = v;
    return CULSE_OK;
}

static culse_err_t r_str(wire_reader_t *r, char *dst, size_t dst_cap) {
    uint8_t n = 0;
    culse_err_t err = r_u8(r, &n);
    if (err != CULSE_OK) return err;
    if ((size_t)n >= dst_cap || r->pos + (size_t)n > r->len) {
        return CULSE_ERR_PROTO;
    }
    if (n > 0U) {
        if (memchr(r->buf + r->pos, '\0', n) != NULL ||
            !culse_utf8_valid((const char *)r->buf + r->pos, n)) {
            return CULSE_ERR_PROTO;
        }
        memcpy(dst, r->buf + r->pos, n);
        r->pos += n;
    }
    dst[n] = '\0';
    return CULSE_OK;
}

culse_err_t culse_wire_peek_header(const uint8_t *buf, size_t len, culse_wire_hdr_t *out_hdr) {
    if (buf == NULL || out_hdr == NULL) return CULSE_ERR_INVAL;
    if (len < CULSE_WIRE_HEADER_BYTES || len > CULSE_MAX_FRAME_BYTES) return CULSE_ERR_PROTO;
    wire_reader_t r = { .buf = buf, .len = len, .pos = 0 };
    if (r_u8(&r, &out_hdr->version) != CULSE_OK ||
        r_u8(&r, &out_hdr->type) != CULSE_OK ||
        r_u16(&r, &out_hdr->flags) != CULSE_OK ||
        r_u32(&r, &out_hdr->seq) != CULSE_OK) {
        return CULSE_ERR_PROTO;
    }
    if (out_hdr->version != CULSE_WIRE_VERSION || out_hdr->flags != 0U) {
        return CULSE_ERR_PROTO;
    }
    return CULSE_OK;
}

static culse_err_t begin_decode(const uint8_t *buf, size_t len, culse_msg_type_t expected_type,
                                culse_wire_hdr_t *out_hdr, wire_reader_t *r) {
    culse_wire_hdr_t hdr;
    culse_err_t err = culse_wire_peek_header(buf, len, &hdr);
    if (err != CULSE_OK) return err;
    if (hdr.type != (uint8_t)expected_type) return CULSE_ERR_PROTO;
    if (out_hdr != NULL) *out_hdr = hdr;
    r->buf = buf;
    r->len = len;
    r->pos = CULSE_WIRE_HEADER_BYTES;
    return CULSE_OK;
}

culse_err_t culse_wire_encode_hello(uint32_t seq, const culse_msg_hello_t *msg,
                                    uint8_t *out, size_t cap, size_t *out_len) {
    if (msg == NULL || out == NULL || out_len == NULL) return CULSE_ERR_INVAL;
    wire_writer_t w = { .buf = out, .cap = cap > CULSE_MAX_FRAME_BYTES ? CULSE_MAX_FRAME_BYTES : cap, .pos = 0 };
    culse_err_t err = w_hdr(&w, CULSE_MSG_HELLO, seq);
    if (err == CULSE_OK) err = w_str(&w, msg->agent_ver, sizeof(msg->agent_ver));
    if (err == CULSE_OK) err = w_str(&w, msg->os_family, sizeof(msg->os_family));
    if (err == CULSE_OK) err = w_str(&w, msg->os_full, sizeof(msg->os_full));
    if (err == CULSE_OK) err = w_str(&w, msg->kernel, sizeof(msg->kernel));
    if (err == CULSE_OK) err = w_str(&w, msg->arch, sizeof(msg->arch));
    if (err == CULSE_OK) err = w_str(&w, msg->virt, sizeof(msg->virt));
    if (err == CULSE_OK) err = w_str(&w, msg->boot_id, sizeof(msg->boot_id));
    if (err == CULSE_OK) err = w_str(&w, msg->ipv4, sizeof(msg->ipv4));
    if (err == CULSE_OK) err = w_str(&w, msg->ipv6, sizeof(msg->ipv6));
    if (err == CULSE_OK) err = w_u16(&w, msg->cpu_cores);
    if (err == CULSE_OK) err = w_u32(&w, msg->cpu_quota_milli);
    if (err == CULSE_OK) err = w_u64(&w, msg->mem_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->swap_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->zram_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->disk_total_bytes);
    if (err == CULSE_OK) *out_len = w.pos;
    return err;
}

culse_err_t culse_wire_decode_hello(const uint8_t *buf, size_t len,
                                    culse_wire_hdr_t *out_hdr, culse_msg_hello_t *out_msg) {
    if (out_msg == NULL) return CULSE_ERR_INVAL;
    memset(out_msg, 0, sizeof(*out_msg));
    wire_reader_t r;
    culse_err_t err = begin_decode(buf, len, CULSE_MSG_HELLO, out_hdr, &r);
    if (err == CULSE_OK) err = r_str(&r, out_msg->agent_ver, sizeof(out_msg->agent_ver));
    if (err == CULSE_OK) err = r_str(&r, out_msg->os_family, sizeof(out_msg->os_family));
    if (err == CULSE_OK) err = r_str(&r, out_msg->os_full, sizeof(out_msg->os_full));
    if (err == CULSE_OK) err = r_str(&r, out_msg->kernel, sizeof(out_msg->kernel));
    if (err == CULSE_OK) err = r_str(&r, out_msg->arch, sizeof(out_msg->arch));
    if (err == CULSE_OK) err = r_str(&r, out_msg->virt, sizeof(out_msg->virt));
    if (err == CULSE_OK) err = r_str(&r, out_msg->boot_id, sizeof(out_msg->boot_id));
    if (err == CULSE_OK) err = r_str(&r, out_msg->ipv4, sizeof(out_msg->ipv4));
    if (err == CULSE_OK) err = r_str(&r, out_msg->ipv6, sizeof(out_msg->ipv6));
    if (err == CULSE_OK) err = r_u16(&r, &out_msg->cpu_cores);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->cpu_quota_milli);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->mem_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->swap_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->zram_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->disk_total_bytes);
    if (err == CULSE_OK && r.pos != r.len) return CULSE_ERR_PROTO;
    return err;
}

culse_err_t culse_wire_encode_metrics(uint32_t seq, const culse_msg_metrics_t *msg,
                                      uint8_t *out, size_t cap, size_t *out_len) {
    if (msg == NULL || out == NULL || out_len == NULL) return CULSE_ERR_INVAL;
    if (msg->cpu_permille > 1000U) return CULSE_ERR_INVAL;
    wire_writer_t w = { .buf = out, .cap = cap > CULSE_MAX_FRAME_BYTES ? CULSE_MAX_FRAME_BYTES : cap, .pos = 0 };
    culse_err_t err = w_hdr(&w, CULSE_MSG_METRICS, seq);
    if (err == CULSE_OK) err = w_u64(&w, msg->ts_mono_ms);
    if (err == CULSE_OK) err = w_u64(&w, msg->uptime_sec);
    if (err == CULSE_OK) err = w_u16(&w, msg->cpu_permille);
    if (err == CULSE_OK) err = w_u16(&w, msg->load1_x100);
    if (err == CULSE_OK) err = w_u16(&w, msg->load5_x100);
    if (err == CULSE_OK) err = w_u16(&w, msg->load15_x100);
    if (err == CULSE_OK) err = w_u64(&w, msg->mem_used_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->mem_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->swap_used_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->swap_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->zram_orig_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->zram_compr_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->zram_mem_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->zram_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->disk_used_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->disk_total_bytes);
    if (err == CULSE_OK) err = w_u64(&w, msg->net_rx_bps);
    if (err == CULSE_OK) err = w_u64(&w, msg->net_tx_bps);
    if (err == CULSE_OK) err = w_u64(&w, msg->net_rx_total);
    if (err == CULSE_OK) err = w_u64(&w, msg->net_tx_total);
    if (err == CULSE_OK) err = w_u64(&w, msg->iface_hash);
    if (err == CULSE_OK) err = w_u32(&w, msg->tcp_conns);
    if (err == CULSE_OK) err = w_u32(&w, msg->udp_conns);
    if (err == CULSE_OK) err = w_u32(&w, msg->procs);
    if (err == CULSE_OK) *out_len = w.pos;
    return err;
}

culse_err_t culse_wire_decode_metrics(const uint8_t *buf, size_t len,
                                      culse_wire_hdr_t *out_hdr, culse_msg_metrics_t *out_msg) {
    if (out_msg == NULL) return CULSE_ERR_INVAL;
    memset(out_msg, 0, sizeof(*out_msg));
    wire_reader_t r;
    culse_err_t err = begin_decode(buf, len, CULSE_MSG_METRICS, out_hdr, &r);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->ts_mono_ms);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->uptime_sec);
    if (err == CULSE_OK) err = r_u16(&r, &out_msg->cpu_permille);
    if (err == CULSE_OK) err = r_u16(&r, &out_msg->load1_x100);
    if (err == CULSE_OK) err = r_u16(&r, &out_msg->load5_x100);
    if (err == CULSE_OK) err = r_u16(&r, &out_msg->load15_x100);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->mem_used_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->mem_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->swap_used_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->swap_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->zram_orig_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->zram_compr_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->zram_mem_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->zram_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->disk_used_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->disk_total_bytes);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->net_rx_bps);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->net_tx_bps);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->net_rx_total);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->net_tx_total);
    if (err == CULSE_OK) err = r_u64(&r, &out_msg->iface_hash);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->tcp_conns);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->udp_conns);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->procs);
    if (err == CULSE_OK && (r.pos != r.len || out_msg->cpu_permille > 1000U)) {
        return CULSE_ERR_PROTO;
    }
    return err;
}

culse_err_t culse_wire_encode_ping_result(uint32_t seq, const culse_msg_ping_result_t *msg,
                                          uint8_t *out, size_t cap, size_t *out_len) {
    if (msg == NULL || out == NULL || out_len == NULL) return CULSE_ERR_INVAL;
    if (msg->count > CULSE_MAX_PING_TARGETS) return CULSE_ERR_LIMIT;
    wire_writer_t w = { .buf = out, .cap = cap > CULSE_MAX_FRAME_BYTES ? CULSE_MAX_FRAME_BYTES : cap, .pos = 0 };
    culse_err_t err = w_hdr(&w, CULSE_MSG_PING_RESULT, seq);
    if (err == CULSE_OK) err = w_u8(&w, msg->count);
    for (uint8_t i = 0; err == CULSE_OK && i < msg->count; i++) {
        err = w_u16(&w, msg->items[i].target_id);
        if (err == CULSE_OK) err = w_u32(&w, msg->items[i].rtt_us);
        if (err == CULSE_OK) err = w_u8(&w, msg->items[i].ok ? 1U : 0U);
    }
    if (err == CULSE_OK) *out_len = w.pos;
    return err;
}

culse_err_t culse_wire_decode_ping_result(const uint8_t *buf, size_t len,
                                          culse_wire_hdr_t *out_hdr, culse_msg_ping_result_t *out_msg) {
    if (out_msg == NULL) return CULSE_ERR_INVAL;
    memset(out_msg, 0, sizeof(*out_msg));
    wire_reader_t r;
    culse_err_t err = begin_decode(buf, len, CULSE_MSG_PING_RESULT, out_hdr, &r);
    if (err == CULSE_OK) err = r_u8(&r, &out_msg->count);
    if (err == CULSE_OK && out_msg->count > CULSE_MAX_PING_TARGETS) return CULSE_ERR_LIMIT;
    for (uint8_t i = 0; err == CULSE_OK && i < out_msg->count; i++) {
        err = r_u16(&r, &out_msg->items[i].target_id);
        if (err == CULSE_OK) err = r_u32(&r, &out_msg->items[i].rtt_us);
        if (err == CULSE_OK) err = r_u8(&r, &out_msg->items[i].ok);
        if (err == CULSE_OK && out_msg->items[i].ok > 1U) return CULSE_ERR_PROTO;
    }
    if (err == CULSE_OK && r.pos != r.len) return CULSE_ERR_PROTO;
    return err;
}

culse_err_t culse_wire_encode_ack(uint32_t seq, const culse_msg_ack_t *msg,
                                  uint8_t *out, size_t cap, size_t *out_len) {
    if (msg == NULL || out == NULL || out_len == NULL) return CULSE_ERR_INVAL;
    wire_writer_t w = { .buf = out, .cap = cap > CULSE_MAX_FRAME_BYTES ? CULSE_MAX_FRAME_BYTES : cap, .pos = 0 };
    culse_err_t err = w_hdr(&w, CULSE_MSG_ACK, seq);
    if (err == CULSE_OK) err = w_u8(&w, msg->status);
    if (err == CULSE_OK) err = w_u32(&w, msg->report_interval_ms);
    if (err == CULSE_OK) err = w_u32(&w, msg->ping_keepalive_ms);
    if (err == CULSE_OK) err = w_u64(&w, (uint64_t)msg->server_utc_sec);
    if (err == CULSE_OK) *out_len = w.pos;
    return err;
}

culse_err_t culse_wire_decode_ack(const uint8_t *buf, size_t len,
                                  culse_wire_hdr_t *out_hdr, culse_msg_ack_t *out_msg) {
    if (out_msg == NULL) return CULSE_ERR_INVAL;
    memset(out_msg, 0, sizeof(*out_msg));
    wire_reader_t r;
    uint64_t ts = 0;
    culse_err_t err = begin_decode(buf, len, CULSE_MSG_ACK, out_hdr, &r);
    if (err == CULSE_OK) err = r_u8(&r, &out_msg->status);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->report_interval_ms);
    if (err == CULSE_OK) err = r_u32(&r, &out_msg->ping_keepalive_ms);
    if (err == CULSE_OK) err = r_u64(&r, &ts);
    if (err == CULSE_OK && r.pos != r.len) return CULSE_ERR_PROTO;
    if (err == CULSE_OK) out_msg->server_utc_sec = (int64_t)ts;
    return err;
}

culse_err_t culse_wire_encode_ping_config(uint32_t seq, const culse_msg_ping_config_t *msg,
                                          uint8_t *out, size_t cap, size_t *out_len) {
    if (msg == NULL || out == NULL || out_len == NULL) return CULSE_ERR_INVAL;
    if (msg->count > CULSE_MAX_PING_TARGETS) return CULSE_ERR_LIMIT;
    wire_writer_t w = { .buf = out, .cap = cap > CULSE_MAX_FRAME_BYTES ? CULSE_MAX_FRAME_BYTES : cap, .pos = 0 };
    culse_err_t err = w_hdr(&w, CULSE_MSG_PING_CONFIG, seq);
    if (err == CULSE_OK) err = w_u8(&w, msg->count);
    for (uint8_t i = 0; err == CULSE_OK && i < msg->count; i++) {
        if (msg->items[i].port == 0U || msg->items[i].interval_sec == 0U) return CULSE_ERR_INVAL;
        err = w_u16(&w, msg->items[i].target_id);
        if (err == CULSE_OK) err = w_u16(&w, msg->items[i].port);
        if (err == CULSE_OK) err = w_u16(&w, msg->items[i].interval_sec);
        if (err == CULSE_OK) err = w_str(&w, msg->items[i].host, sizeof(msg->items[i].host));
    }
    if (err == CULSE_OK) *out_len = w.pos;
    return err;
}

culse_err_t culse_wire_decode_ping_config(const uint8_t *buf, size_t len,
                                          culse_wire_hdr_t *out_hdr, culse_msg_ping_config_t *out_msg) {
    if (out_msg == NULL) return CULSE_ERR_INVAL;
    memset(out_msg, 0, sizeof(*out_msg));
    wire_reader_t r;
    culse_err_t err = begin_decode(buf, len, CULSE_MSG_PING_CONFIG, out_hdr, &r);
    if (err == CULSE_OK) err = r_u8(&r, &out_msg->count);
    if (err == CULSE_OK && out_msg->count > CULSE_MAX_PING_TARGETS) return CULSE_ERR_LIMIT;
    for (uint8_t i = 0; err == CULSE_OK && i < out_msg->count; i++) {
        err = r_u16(&r, &out_msg->items[i].target_id);
        if (err == CULSE_OK) err = r_u16(&r, &out_msg->items[i].port);
        if (err == CULSE_OK) err = r_u16(&r, &out_msg->items[i].interval_sec);
        if (err == CULSE_OK) err = r_str(&r, out_msg->items[i].host, sizeof(out_msg->items[i].host));
        if (err == CULSE_OK && (out_msg->items[i].port == 0U || out_msg->items[i].interval_sec == 0U ||
                                out_msg->items[i].host[0] == '\0')) {
            return CULSE_ERR_PROTO;
        }
    }
    if (err == CULSE_OK && r.pos != r.len) return CULSE_ERR_PROTO;
    return err;
}
