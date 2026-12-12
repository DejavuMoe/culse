#ifndef CULSE_COLLECTOR_H
#define CULSE_COLLECTOR_H

#include "culse/common.h"
#include "culse/wire.h"

typedef enum {
    CULSE_NL_UNTRIED = 0,
    CULSE_NL_ACTIVE,
    CULSE_NL_FALLBACK
} culse_netlink_state_t;

typedef enum {
    CULSE_CG_UNKNOWN = 0,
    CULSE_CG_V2,
    CULSE_CG_V1,
    CULSE_CG_NONE
} culse_cgroup_mode_t;

typedef struct {
    bool                  has_cpu_prev;
    uint64_t              prev_cpu_busy;
    uint64_t              prev_cpu_total;

    bool                  has_net_prev;
    uint64_t              prev_net_ms;
    uint64_t              prev_net_rx;
    uint64_t              prev_net_tx;
    uint64_t              prev_iface_hash;

    uint64_t              last_disk_ms;
    uint64_t              cached_disk_used;
    uint64_t              cached_disk_total;

    uint64_t              last_zram_probe_ms;
    bool                  zram_present;
    culse_cgroup_mode_t   cg_mode;

    culse_netlink_state_t nl_state;
    int                   nl_fd;
    uint32_t              nl_seq;
} culse_collector_t;

void culse_collector_init(culse_collector_t *c);
void culse_collector_destroy(culse_collector_t *c);

/* Populate static node identity & hardware totals (for HELLO message) */
culse_err_t culse_collect_hello(culse_msg_hello_t *out);

/* Populate dynamic point-in-time telemetry (for METRICS message) */
culse_err_t culse_collect_metrics(culse_collector_t *c, culse_msg_metrics_t *out);

/* Pure helper exposed for unit testing /sys/block/zramN/mm_stat parsing */
bool culse_parse_zram_mm_stat(const char *line,
                              uint64_t *out_orig,
                              uint64_t *out_compr,
                              uint64_t *out_mem);

/*
 * Sum rx/tx byte counters from a /proc/net/dev style file, skipping loopback, known virtual
 * name prefixes and interfaces that sit on top of other interfaces (bridges, bonds, VLANs, per
 * sysfs under sys_class_net), so traffic is counted once at the lowest layer. Exposed with
 * explicit paths so tests can use a fake root.
 */
culse_err_t culse_net_totals_from(const char *proc_net_dev, const char *sys_class_net,
                                  uint64_t *rx_total, uint64_t *tx_total, uint64_t *iface_hash);

#endif /* CULSE_COLLECTOR_H */
