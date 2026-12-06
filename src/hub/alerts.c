#include "culse/alerts.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/version.h"

#include "yyjson.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static culse_err_t post_json(const char *url_str, const char *secret_hdr, const char *json_body) {
    culse_url_t u;
    culse_err_t err = culse_url_parse(url_str, &u);
    if (err != CULSE_OK) return err;
    if (strcmp(u.scheme, "http") != 0 && strcmp(u.scheme, "https") != 0) {
        return CULSE_ERR_INVAL;
    }

    culse_conn_t *conn = NULL;
    err = culse_conn_connect(u.host, u.port, u.is_tls, 5000U, &conn);
    if (err != CULSE_OK) return err;

    char host_hdr[160];
    if (!culse_http_format_host(u.host, u.port, u.is_tls, host_hdr, sizeof(host_hdr))) {
        culse_conn_close(conn);
        return CULSE_ERR_INVAL;
    }

    char clean_secret[128];
    culse_strlcpy_clean(clean_secret, sizeof(clean_secret), secret_hdr);

    size_t blen = strlen(json_body);
    char hdr[1024];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST %s HTTP/1.1\r\n"
                      "Host: %s\r\n"
                      "User-Agent: %s\r\n"
                      "Content-Type: application/json\r\n"
                      "%s%s%s"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n"
                      "\r\n",
                      u.path, host_hdr, CULSE_USER_AGENT,
                      clean_secret[0] ? "X-Culse-Secret: " : "",
                      clean_secret[0] ? clean_secret : "",
                      clean_secret[0] ? "\r\n" : "",
                      blen);
    culse_wipe(clean_secret, sizeof(clean_secret));
    if (hn <= 0 || (size_t)hn >= sizeof(hdr)) {
        culse_wipe(hdr, sizeof(hdr));
        culse_conn_close(conn);
        return CULSE_ERR_LIMIT;
    }

    err = culse_conn_write_all(conn, (const uint8_t *)hdr, (size_t)hn);
    culse_wipe(hdr, sizeof(hdr));
    if (err == CULSE_OK) {
        err = culse_conn_write_all(conn, (const uint8_t *)json_body, blen);
    }

    if (err == CULSE_OK) {
        uint8_t rbuf[4096];
        size_t rlen = 0;
        culse_http_resp_t resp;
        culse_http_parse_status_t pr = CULSE_HTTP_NEED_MORE;
        while (rlen < sizeof(rbuf)) {
            ssize_t n = culse_conn_read(conn, rbuf + rlen, sizeof(rbuf) - rlen);
            if (n <= 0) break;
            rlen += (size_t)n;
            pr = culse_http_parse_response((const char *)rbuf, rlen, &resp);
            if (pr != CULSE_HTTP_NEED_MORE) break;
        }
        if (pr == CULSE_HTTP_OK && resp.status_code >= 200 && resp.status_code < 300) {
            err = CULSE_OK;
        } else {
            err = CULSE_ERR_IO;
        }
    }

    culse_conn_close(conn);
    return err;
}

culse_err_t culse_alert_send_sync(const culse_alert_cfg_t *cfg,
                                  const char *event_type,
                                  const char *node_id,
                                  const char *message) {
    if (cfg == NULL || message == NULL) return CULSE_ERR_INVAL;
    bool attempted = false;
    bool any_ok = false;

    /* 1. Telegram Bot API */
    if (cfg->tg_bot_token[0] != '\0' && cfg->tg_chat_id[0] != '\0') {
        attempted = true;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "chat_id", cfg->tg_chat_id);
            yyjson_mut_obj_add_str(doc, root, "text", message);
            char *body = yyjson_mut_write(doc, 0, NULL);
            if (body != NULL) {
                char url[320];
                (void)snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/sendMessage", cfg->tg_bot_token);
                if (post_json(url, NULL, body) == CULSE_OK) {
                    any_ok = true;
                } else {
                    CULSE_LOGW("alerts", "telegram dispatch failed for event=%s", event_type ? event_type : "alert");
                }
                free(body);
            }
            yyjson_mut_doc_free(doc);
        }
    }

    /* 2. Webhook */
    if (cfg->webhook_url[0] != '\0') {
        attempted = true;
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (doc != NULL) {
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "event", event_type ? event_type : "alert");
            yyjson_mut_obj_add_str(doc, root, "node_id", node_id ? node_id : "");
            yyjson_mut_obj_add_str(doc, root, "message", message);
            yyjson_mut_obj_add_int(doc, root, "ts", culse_now_utc_sec());
            char *body = yyjson_mut_write(doc, 0, NULL);
            if (body != NULL) {
                if (post_json(cfg->webhook_url, cfg->webhook_secret, body) == CULSE_OK) {
                    any_ok = true;
                } else {
                    CULSE_LOGW("alerts", "webhook dispatch failed for %s", cfg->webhook_url);
                }
                free(body);
            }
            yyjson_mut_doc_free(doc);
        }
    }

    if (!attempted) return CULSE_ERR_INVAL;
    return any_ok ? CULSE_OK : CULSE_ERR_IO;
}

#define CULSE_MAX_ALERT_THREADS 16U

static pthread_mutex_t g_alert_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned        g_alert_active = 0U;

typedef struct {
    culse_alert_cfg_t cfg;
    char              event_type[32];
    char              node_id[32];
    char              message[256];
} async_alert_job_t;

static void *alert_thread_fn(void *arg) {
    async_alert_job_t *job = (async_alert_job_t *)arg;
    (void)culse_alert_send_sync(&job->cfg, job->event_type, job->node_id, job->message);
    free(job);
    pthread_mutex_lock(&g_alert_mu);
    if (g_alert_active > 0U) g_alert_active--;
    pthread_mutex_unlock(&g_alert_mu);
    return NULL;
}

void culse_alert_dispatch_async(const culse_alert_cfg_t *cfg,
                                const char *event_type,
                                const char *node_id,
                                const char *message) {
    if (cfg == NULL || message == NULL) return;
    if (cfg->tg_bot_token[0] == '\0' && cfg->webhook_url[0] == '\0') return;

    pthread_mutex_lock(&g_alert_mu);
    if (g_alert_active >= CULSE_MAX_ALERT_THREADS) {
        pthread_mutex_unlock(&g_alert_mu);
        CULSE_LOGW("alerts", "alert worker limit (%u) reached; dropping event=%s",
                   CULSE_MAX_ALERT_THREADS, event_type ? event_type : "alert");
        return;
    }
    g_alert_active++;
    pthread_mutex_unlock(&g_alert_mu);

    async_alert_job_t *job = calloc(1U, sizeof(*job));
    if (job == NULL) {
        pthread_mutex_lock(&g_alert_mu);
        if (g_alert_active > 0U) g_alert_active--;
        pthread_mutex_unlock(&g_alert_mu);
        return;
    }
    job->cfg = *cfg;
    if (event_type) (void)snprintf(job->event_type, sizeof(job->event_type), "%s", event_type);
    if (node_id)    (void)snprintf(job->node_id, sizeof(job->node_id), "%s", node_id);
    (void)snprintf(job->message, sizeof(job->message), "%s", message);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* Room for a mbedTLS handshake under musl (default musl thread stack is 128 KiB) */
    (void)pthread_attr_setstacksize(&attr, 512U * 1024U);
    if (pthread_create(&th, &attr, alert_thread_fn, job) != 0) {
        free(job);
        pthread_mutex_lock(&g_alert_mu);
        if (g_alert_active > 0U) g_alert_active--;
        pthread_mutex_unlock(&g_alert_mu);
    }
    pthread_attr_destroy(&attr);
}
