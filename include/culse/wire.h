#ifndef CULSE_WIRE_H
#define CULSE_WIRE_H

#include "culse/common.h"
#include "culse/version.h"

#define CULSE_WIRE_HEADER_BYTES 8U

typedef enum {
    CULSE_MSG_HELLO       = 0x01, /* Agent -> Hub */
    CULSE_MSG_METRICS     = 0x02, /* Agent -> Hub */
    CULSE_MSG_PING_RESULT = 0x03, /* Agent -> Hub */
    CULSE_MSG_ACK         = 0x81, /* Hub -> Agent */
    CULSE_MSG_PING_CONFIG = 0x82  /* Hub -> Agent (read-only TCPing targets) */
} culse_msg_type_t;

typedef struct {
    uint8_t  version;
    uint8_t  type;
    uint16_t flags;
    uint32_t seq;
} culse_wire_hdr_t;

typedef struct {
    char     agent_ver[32];
    char     os_family[32];
    char     os_full[64];
    char     kernel[64];
    char     arch[24];
    char     virt[24];
    char     boot_id[48];
    char     ipv4[16];        /* source address of the default IPv4 route, "" if none */
    char     ipv6[46];        /* source address of the default IPv6 route, "" if none */
    uint16_t cpu_cores;
    uint32_t cpu_quota_milli;
    uint64_t mem_total_bytes;
    uint64_t swap_total_bytes;
    uint64_t zram_total_bytes;
    uint64_t disk_total_bytes;
} culse_msg_hello_t;

typedef struct {
    uint64_t ts_mono_ms;
    uint64_t uptime_sec;
    uint16_t cpu_permille;    /* 0..1000 (0.1% steps) */
    uint16_t load1_x100;
    uint16_t load5_x100;
    uint16_t load15_x100;
    uint64_t mem_used_bytes;
    uint64_t mem_total_bytes;
    uint64_t swap_used_bytes;
    uint64_t swap_total_bytes;
    uint64_t zram_orig_bytes;
    uint64_t zram_compr_bytes;
    uint64_t zram_mem_bytes;
    uint64_t zram_total_bytes;
    uint64_t disk_used_bytes;
    uint64_t disk_total_bytes;
    uint64_t net_rx_bps;
    uint64_t net_tx_bps;
    uint64_t net_rx_total;
    uint64_t net_tx_total;
    uint64_t iface_hash;
    uint32_t tcp_conns;
    uint32_t udp_conns;
    uint32_t procs;
} culse_msg_metrics_t;

typedef struct {
    uint16_t target_id;
    uint32_t rtt_us;
    uint8_t  ok;
} culse_ping_sample_t;

typedef struct {
    uint8_t             count;
    culse_ping_sample_t items[CULSE_MAX_PING_TARGETS];
} culse_msg_ping_result_t;

typedef struct {
    uint8_t  status; /* 0 = ok */
    uint32_t report_interval_ms;
    uint32_t ping_keepalive_ms;
    int64_t  server_utc_sec;
} culse_msg_ack_t;

typedef struct {
    uint16_t target_id;
    uint16_t port;
    uint16_t interval_sec;
    char     host[128];
} culse_ping_target_wire_t;

typedef struct {
    uint8_t                  count;
    culse_ping_target_wire_t items[CULSE_MAX_PING_TARGETS];
} culse_msg_ping_config_t;

/* Peek header without consuming payload */
culse_err_t culse_wire_peek_header(const uint8_t *buf, size_t len, culse_wire_hdr_t *out_hdr);

/* Encoders */
culse_err_t culse_wire_encode_hello(uint32_t seq, const culse_msg_hello_t *msg,
                                    uint8_t *out, size_t cap, size_t *out_len);
culse_err_t culse_wire_encode_metrics(uint32_t seq, const culse_msg_metrics_t *msg,
                                      uint8_t *out, size_t cap, size_t *out_len);
culse_err_t culse_wire_encode_ping_result(uint32_t seq, const culse_msg_ping_result_t *msg,
                                          uint8_t *out, size_t cap, size_t *out_len);
culse_err_t culse_wire_encode_ack(uint32_t seq, const culse_msg_ack_t *msg,
                                  uint8_t *out, size_t cap, size_t *out_len);
culse_err_t culse_wire_encode_ping_config(uint32_t seq, const culse_msg_ping_config_t *msg,
                                          uint8_t *out, size_t cap, size_t *out_len);

/* Decoders (validate header version, msg type, and exact payload bounds) */
culse_err_t culse_wire_decode_hello(const uint8_t *buf, size_t len,
                                    culse_wire_hdr_t *out_hdr, culse_msg_hello_t *out_msg);
culse_err_t culse_wire_decode_metrics(const uint8_t *buf, size_t len,
                                      culse_wire_hdr_t *out_hdr, culse_msg_metrics_t *out_msg);
culse_err_t culse_wire_decode_ping_result(const uint8_t *buf, size_t len,
                                          culse_wire_hdr_t *out_hdr, culse_msg_ping_result_t *out_msg);
culse_err_t culse_wire_decode_ack(const uint8_t *buf, size_t len,
                                  culse_wire_hdr_t *out_hdr, culse_msg_ack_t *out_msg);
culse_err_t culse_wire_decode_ping_config(const uint8_t *buf, size_t len,
                                          culse_wire_hdr_t *out_hdr, culse_msg_ping_config_t *out_msg);

#endif /* CULSE_WIRE_H */
