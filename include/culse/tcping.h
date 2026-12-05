#ifndef CULSE_TCPING_H
#define CULSE_TCPING_H

#include "culse/common.h"
#include "culse/wire.h"

typedef struct {
    culse_msg_ping_config_t cfg;
    uint64_t                next_due_ms[CULSE_MAX_PING_TARGETS];
} culse_tcping_sched_t;

void culse_tcping_init(culse_tcping_sched_t *s);
void culse_tcping_update_config(culse_tcping_sched_t *s, const culse_msg_ping_config_t *cfg);

/* Single non-blocking TCP connect probe (returns true on connected, fills rtt_us) */
bool culse_tcping_probe(const char *host, uint16_t port, uint32_t timeout_ms, uint32_t *out_rtt_us);

/* Run any due probes and populate out_res (returns true if at least one sample was collected) */
bool culse_tcping_tick(culse_tcping_sched_t *s, uint64_t now_ms, culse_msg_ping_result_t *out_res);

#endif /* CULSE_TCPING_H */
