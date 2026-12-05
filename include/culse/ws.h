#ifndef CULSE_WS_H
#define CULSE_WS_H

#include "culse/common.h"
#include "culse/version.h"

#define CULSE_WS_KEY_B64_LEN    24U
#define CULSE_WS_ACCEPT_B64_LEN 28U
#define CULSE_WS_MAX_HDR_BYTES  14U
/* Outbound server->browser /ws/live state snapshots may exceed the 64 KiB inbound cap for large fleets */
#define CULSE_MAX_LIVE_FRAME_BYTES (512U * 1024U)

typedef enum {
    CULSE_WS_OP_CONT   = 0x0,
    CULSE_WS_OP_TEXT   = 0x1,
    CULSE_WS_OP_BINARY = 0x2,
    CULSE_WS_OP_CLOSE  = 0x8,
    CULSE_WS_OP_PING   = 0x9,
    CULSE_WS_OP_PONG   = 0xA
} culse_ws_opcode_t;

typedef enum {
    CULSE_WS_DEC_OK        = 0,
    CULSE_WS_DEC_NEED_MORE = 1,
    CULSE_WS_DEC_ERR       = -1
} culse_ws_dec_status_t;

typedef struct {
    bool     fin;
    uint8_t  opcode;
    bool     masked;
    uint8_t  mask_key[4];
    size_t   header_len;
    size_t   payload_len;
    size_t   frame_len;
} culse_ws_frame_t;

/* Generate a random 16-byte Base64-encoded Sec-WebSocket-Key (dst_cap >= 25) */
culse_err_t culse_ws_make_client_key(char *dst, size_t dst_cap);

/* Compute RFC 6455 Sec-WebSocket-Accept from Sec-WebSocket-Key (dst_cap >= 29) */
culse_err_t culse_ws_accept_key(const char *client_key, char *dst, size_t dst_cap);

/* Encode a single WebSocket frame (capped at CULSE_MAX_FRAME_BYTES) */
culse_err_t culse_ws_encode_frame(uint8_t opcode, bool fin, bool mask,
                                  const uint8_t *payload, size_t payload_len,
                                  uint8_t *out, size_t out_cap, size_t *out_len);

/* Encode a single WebSocket frame with an explicit payload ceiling (e.g. outbound /ws/live JSON) */
culse_err_t culse_ws_encode_frame_ex(uint8_t opcode, bool fin, bool mask,
                                     const uint8_t *payload, size_t payload_len,
                                     size_t max_payload,
                                     uint8_t *out, size_t out_cap, size_t *out_len);

/*
 * Parse and validate one WebSocket frame header + check if full payload is present.
 * expect_masked: true when server decodes client frames; false when client decodes server frames.
 * On CULSE_WS_DEC_OK, caller may unmask payload in-place via culse_ws_unmask().
 */
culse_ws_dec_status_t culse_ws_decode_frame(const uint8_t *buf, size_t len,
                                            bool expect_masked,
                                            culse_ws_frame_t *out_frame);

void culse_ws_unmask(uint8_t *payload, size_t payload_len, const uint8_t mask_key[4]);

#endif /* CULSE_WS_H */
