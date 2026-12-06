#ifndef CULSE_TCPING_H
#define CULSE_TCPING_H

#include "culse/common.h"
#include "culse/wire.h"

#include <pthread.h>

typedef struct {
    culse_msg_ping_config_t cfg;
    uint64_t                next_due_ms[CULSE_MAX_PING_TARGETS];
} culse_tcping_sched_t;

typedef enum {
    CULSE_TCPING_STOPPED = 0,
    CULSE_TCPING_IDLE,
    CULSE_TCPING_RUNNING,
    CULSE_TCPING_STOPPING
} culse_tcping_worker_state_t;

typedef struct {
    pthread_mutex_t             mu;
    pthread_cond_t              cv;
    pthread_t                   th;
    culse_tcping_worker_state_t state;
    bool                        initialized;
    uint32_t                    cfg_gen;
    culse_msg_ping_config_t     cfg;
    bool                        has_result;
    culse_msg_ping_result_t     result;
} culse_tcping_worker_t;

void culse_tcping_init(culse_tcping_sched_t *s);
void culse_tcping_update_config(culse_tcping_sched_t *s, const culse_msg_ping_config_t *cfg);

/* Single non-blocking TCP connect probe (returns true on connected, fills rtt_us) */
bool culse_tcping_probe(const char *host, uint16_t port, uint32_t timeout_ms, uint32_t *out_rtt_us);

/* Run any due probes and populate out_res (returns true if at least one sample was collected) */
bool culse_tcping_tick(culse_tcping_sched_t *s, uint64_t now_ms, culse_msg_ping_result_t *out_res);

/* Background worker so blocking DNS/TCPing timeouts never stall the agent telemetry loop */
bool culse_tcping_worker_start(culse_tcping_worker_t *w);
void culse_tcping_worker_set_config(culse_tcping_worker_t *w, const culse_msg_ping_config_t *cfg);
bool culse_tcping_worker_take(culse_tcping_worker_t *w, culse_msg_ping_result_t *out_res);
void culse_tcping_worker_stop(culse_tcping_worker_t *w);

#endif /* CULSE_TCPING_H */
