#ifndef CULSE_ALERTS_H
#define CULSE_ALERTS_H

#include "culse/common.h"

typedef struct {
    char tg_bot_token[128];
    char tg_chat_id[64];
    char webhook_url[256];
    char webhook_secret[128];
} culse_alert_cfg_t;

/* Send one alert synchronously (returns CULSE_OK if at least one configured channel succeeded) */
culse_err_t culse_alert_send_sync(const culse_alert_cfg_t *cfg,
                                  const char *event_type,
                                  const char *node_id,
                                  const char *message);

/* Fire-and-forget alert on a detached worker thread so epoll loop never blocks */
void culse_alert_dispatch_async(const culse_alert_cfg_t *cfg,
                                const char *event_type,
                                const char *node_id,
                                const char *message);

#endif /* CULSE_ALERTS_H */
