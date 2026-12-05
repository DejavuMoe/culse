#ifndef CULSE_AGENT_CLIENT_H
#define CULSE_AGENT_CLIENT_H

#include "culse/common.h"

#include <signal.h>

typedef struct {
    const char *hub_url;
    const char *token;
    uint32_t    report_interval_ms; /* default 2000 */
    uint32_t    keepalive_ms;       /* default 25000 */
    uint32_t    connect_timeout_ms; /* default 10000 */
} culse_agent_opts_t;

/* Run a single WebSocket reporting session until error, close, or *stop_flag != 0 */
culse_err_t culse_agent_run_session(const culse_agent_opts_t *opts,
                                    volatile sig_atomic_t *stop_flag);

/* Run forever with exponential backoff + jitter until *stop_flag != 0 */
void culse_agent_run_forever(const culse_agent_opts_t *opts,
                             volatile sig_atomic_t *stop_flag);

#endif /* CULSE_AGENT_CLIENT_H */
