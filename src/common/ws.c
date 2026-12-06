#include "culse/ws.h"

#include <string.h>

/* Minimal RFC 3174 SHA-1 used exclusively for RFC 6455 Sec-WebSocket-Accept */
typedef struct {
    uint32_t state[5];
    uint64_t count_bits;
    uint8_t  buf[64];
    size_t   buf_len;
} sha1_ctx_t;

static uint32_t rol32(uint32_t v, unsigned n) {
    return (v << n) | (v >> (32U - n));
}

static void sha1_transform(uint32_t st[5], const uint8_t blk[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)blk[i * 4] << 24U) |
               ((uint32_t)blk[i * 4 + 1] << 16U) |
               ((uint32_t)blk[i * 4 + 2] << 8U) |
               (uint32_t)blk[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1U);
    }

    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5A827999U; }
        else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ED9EBA1U; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8F1BBCDCU; }
        else             { f = b ^ c ^ d;                      k = 0xCA62C1D6U; }
        uint32_t tmp = rol32(a, 5U) + f + e + k + w[i];
        e = d; d = c; c = rol32(b, 30U); b = a; a = tmp;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

static void sha1_compute(const uint8_t *data, size_t len, uint8_t out[20]) {
    sha1_ctx_t ctx;
    ctx.state[0] = 0x67452301U;
    ctx.state[1] = 0xEFCDAB89U;
    ctx.state[2] = 0x98BADCFEU;
    ctx.state[3] = 0x10325476U;
    ctx.state[4] = 0xC3D2E1F0U;
    ctx.count_bits = (uint64_t)len * 8ULL;
    ctx.buf_len = 0;

    size_t off = 0;
    while (off + 64U <= len) {
        sha1_transform(ctx.state, data + off);
        off += 64U;
    }
    ctx.buf_len = len - off;
    if (ctx.buf_len > 0U) {
        memcpy(ctx.buf, data + off, ctx.buf_len);
    }
    ctx.buf[ctx.buf_len++] = 0x80U;
    if (ctx.buf_len > 56U) {
        memset(ctx.buf + ctx.buf_len, 0, 64U - ctx.buf_len);
        sha1_transform(ctx.state, ctx.buf);
        ctx.buf_len = 0;
    }
    memset(ctx.buf + ctx.buf_len, 0, 56U - ctx.buf_len);
    for (int i = 0; i < 8; i++) {
        ctx.buf[56 + i] = (uint8_t)((ctx.count_bits >> (unsigned)((7 - i) * 8)) & 0xFFU);
    }
    sha1_transform(ctx.state, ctx.buf);

    for (int i = 0; i < 5; i++) {
        out[i * 4]     = (uint8_t)(ctx.state[i] >> 24U);
        out[i * 4 + 1] = (uint8_t)((ctx.state[i] >> 16U) & 0xFFU);
        out[i * 4 + 2] = (uint8_t)((ctx.state[i] >> 8U) & 0xFFU);
        out[i * 4 + 3] = (uint8_t)(ctx.state[i] & 0xFFU);
    }
}

static size_t base64_encode(const uint8_t *src, size_t len, char *dst) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, o = 0;
    while (i + 3U <= len) {
        uint32_t v = ((uint32_t)src[i] << 16U) | ((uint32_t)src[i + 1] << 8U) | src[i + 2];
        dst[o++] = tbl[(v >> 18U) & 0x3FU];
        dst[o++] = tbl[(v >> 12U) & 0x3FU];
        dst[o++] = tbl[(v >> 6U) & 0x3FU];
        dst[o++] = tbl[v & 0x3FU];
        i += 3U;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16U;
        if (i + 1U < len) v |= (uint32_t)src[i + 1] << 8U;
        dst[o++] = tbl[(v >> 18U) & 0x3FU];
        dst[o++] = tbl[(v >> 12U) & 0x3FU];
        dst[o++] = (i + 1U < len) ? tbl[(v >> 6U) & 0x3FU] : '=';
        dst[o++] = '=';
    }
    dst[o] = '\0';
    return o;
}

culse_err_t culse_ws_make_client_key(char *dst, size_t dst_cap) {
    if (dst == NULL || dst_cap < CULSE_WS_KEY_B64_LEN + 1U) {
        return CULSE_ERR_INVAL;
    }
    uint8_t nonce[16];
    culse_err_t err = culse_random_bytes(nonce, sizeof(nonce));
    if (err != CULSE_OK) return err;
    (void)base64_encode(nonce, sizeof(nonce), dst);
    return CULSE_OK;
}

culse_err_t culse_ws_accept_key(const char *client_key, char *dst, size_t dst_cap) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    if (client_key == NULL || dst == NULL || dst_cap < CULSE_WS_ACCEPT_B64_LEN + 1U) {
        return CULSE_ERR_INVAL;
    }
    size_t klen = strnlen(client_key, 128U);
    if (klen == 0U || klen >= 128U) {
        return CULSE_ERR_INVAL;
    }

    uint8_t concat[128 + 36];
    memcpy(concat, client_key, klen);
    memcpy(concat + klen, guid, sizeof(guid) - 1U);

    uint8_t digest[20];
    sha1_compute(concat, klen + (sizeof(guid) - 1U), digest);
    (void)base64_encode(digest, sizeof(digest), dst);
    return CULSE_OK;
}

void culse_ws_unmask(uint8_t *payload, size_t payload_len, const uint8_t mask_key[4]) {
    uint32_t mask32;
    memcpy(&mask32, mask_key, sizeof(mask32));
    size_t i = 0;
    for (; i + 4U <= payload_len; i += 4U) {
        uint32_t v;
        memcpy(&v, payload + i, sizeof(v));
        v ^= mask32;
        memcpy(payload + i, &v, sizeof(v));
    }
    for (; i < payload_len; i++) {
        payload[i] ^= mask_key[i & 3U];
    }
}

static bool is_control_opcode(uint8_t op) {
    return (op & 0x08U) != 0U;
}

static bool is_valid_opcode(uint8_t op) {
    switch (op) {
        case CULSE_WS_OP_CONT:
        case CULSE_WS_OP_TEXT:
        case CULSE_WS_OP_BINARY:
        case CULSE_WS_OP_CLOSE:
        case CULSE_WS_OP_PING:
        case CULSE_WS_OP_PONG:
            return true;
        default:
            return false;
    }
}

culse_err_t culse_ws_encode_frame_ex(uint8_t opcode, bool fin, bool mask,
                                     const uint8_t *payload, size_t payload_len,
                                     size_t max_payload,
                                     uint8_t *out, size_t out_cap, size_t *out_len) {
    if (out == NULL || out_len == NULL || !is_valid_opcode(opcode)) {
        return CULSE_ERR_INVAL;
    }
    if (payload == NULL && payload_len > 0U) {
        return CULSE_ERR_INVAL;
    }
    if (payload_len > max_payload) {
        return CULSE_ERR_LIMIT;
    }
    if (is_control_opcode(opcode) && (!fin || payload_len > 125U)) {
        return CULSE_ERR_PROTO;
    }

    size_t hdr_len = 2U;
    if (payload_len >= 126U && payload_len <= 65535U) {
        hdr_len += 2U;
    } else if (payload_len > 65535U) {
        hdr_len += 8U;
    }
    if (mask) {
        hdr_len += 4U;
    }
    if (hdr_len + payload_len > out_cap) {
        return CULSE_ERR_LIMIT;
    }

    size_t pos = 0;
    out[pos++] = (uint8_t)((fin ? 0x80U : 0x00U) | (opcode & 0x0FU));

    uint8_t mask_bit = mask ? 0x80U : 0x00U;
    if (payload_len < 126U) {
        out[pos++] = (uint8_t)(mask_bit | payload_len);
    } else if (payload_len <= 65535U) {
        out[pos++] = (uint8_t)(mask_bit | 126U);
        out[pos++] = (uint8_t)((payload_len >> 8U) & 0xFFU);
        out[pos++] = (uint8_t)(payload_len & 0xFFU);
    } else {
        out[pos++] = (uint8_t)(mask_bit | 127U);
        uint64_t plen64 = (uint64_t)payload_len;
        for (int i = 7; i >= 0; i--) {
            out[pos++] = (uint8_t)((plen64 >> (unsigned)(i * 8)) & 0xFFU);
        }
    }

    uint8_t mask_key[4] = {0, 0, 0, 0};
    if (mask) {
        culse_err_t err = culse_random_bytes(mask_key, sizeof(mask_key));
        if (err != CULSE_OK) return err;
        memcpy(out + pos, mask_key, 4U);
        pos += 4U;
    }

    if (payload_len > 0U) {
        memcpy(out + pos, payload, payload_len);
        if (mask) {
            culse_ws_unmask(out + pos, payload_len, mask_key);
        }
        pos += payload_len;
    }

    *out_len = pos;
    return CULSE_OK;
}

culse_err_t culse_ws_encode_frame(uint8_t opcode, bool fin, bool mask,
                                  const uint8_t *payload, size_t payload_len,
                                  uint8_t *out, size_t out_cap, size_t *out_len) {
    return culse_ws_encode_frame_ex(opcode, fin, mask, payload, payload_len,
                                    CULSE_MAX_FRAME_BYTES, out, out_cap, out_len);
}

culse_ws_dec_status_t culse_ws_decode_frame(const uint8_t *buf, size_t len,
                                            bool expect_masked,
                                            culse_ws_frame_t *out_frame) {
    if (buf == NULL || out_frame == NULL) {
        return CULSE_WS_DEC_ERR;
    }
    memset(out_frame, 0, sizeof(*out_frame));

    if (len < 2U) {
        return CULSE_WS_DEC_NEED_MORE;
    }

    uint8_t b0 = buf[0];
    uint8_t b1 = buf[1];
    if ((b0 & 0x70U) != 0U) {
        /* RSV1..3 must be zero (no negotiated extensions) */
        return CULSE_WS_DEC_ERR;
    }

    bool fin = (b0 & 0x80U) != 0U;
    uint8_t op = b0 & 0x0FU;
    bool masked = (b1 & 0x80U) != 0U;
    uint64_t plen = b1 & 0x7FU;

    if (!is_valid_opcode(op) || masked != expect_masked) {
        return CULSE_WS_DEC_ERR;
    }

    size_t pos = 2U;
    if (plen == 126U) {
        if (len < pos + 2U) return CULSE_WS_DEC_NEED_MORE;
        plen = ((uint64_t)buf[pos] << 8U) | buf[pos + 1U];
        pos += 2U;
        if (plen < 126U) return CULSE_WS_DEC_ERR; /* non-canonical length */
    } else if (plen == 127U) {
        if (len < pos + 8U) return CULSE_WS_DEC_NEED_MORE;
        if ((buf[pos] & 0x80U) != 0U) return CULSE_WS_DEC_ERR; /* MSB must be 0 */
        plen = 0;
        for (size_t i = 0; i < 8U; i++) {
            plen = (plen << 8U) | buf[pos + i];
        }
        pos += 8U;
        if (plen <= 65535U) return CULSE_WS_DEC_ERR; /* non-canonical length */
    }

    if (plen > CULSE_MAX_FRAME_BYTES) {
        return CULSE_WS_DEC_ERR;
    }
    if (is_control_opcode(op) && (!fin || plen > 125U)) {
        return CULSE_WS_DEC_ERR;
    }

    if (masked) {
        if (len < pos + 4U) return CULSE_WS_DEC_NEED_MORE;
        memcpy(out_frame->mask_key, buf + pos, 4U);
        pos += 4U;
    }

    if (len < pos + (size_t)plen) {
        return CULSE_WS_DEC_NEED_MORE;
    }

    out_frame->fin = fin;
    out_frame->opcode = op;
    out_frame->header_len = pos;
    out_frame->payload_len = (size_t)plen;
    out_frame->frame_len = pos + (size_t)plen;
    return CULSE_WS_DEC_OK;
}
