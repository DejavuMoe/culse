#include "culse/alerts.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/version.h"

#include "yyjson.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TELEGRAM_API_DEFAULT "https://api.telegram.org"

static _Atomic(const char *) g_telegram_api = NULL;

void culse_alert_set_telegram_api(const char *base_url) {
    atomic_store(&g_telegram_api, base_url);
}

bool culse_alert_cfg_has_channel(const culse_alert_cfg_t *cfg) {
    if (cfg == NULL) return false;
    return (cfg->tg_bot_token[0] != '\0' && cfg->tg_chat_id[0] != '\0') || cfg->webhook_url[0] != '\0';
}

/*
 * Outcome of one POST: CULSE_OK for a 2xx answer. *out_status is the HTTP status of the answer
 * when one was read (whatever it was), 0 when none came.
 */
static culse_err_t post_json(const char *url_str, const char *secret_hdr, const char *json_body,
                             int *out_status) {
    *out_status = 0;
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
    culse_wipe(&u, sizeof(u));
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
        if (pr == CULSE_HTTP_OK) *out_status = resp.status_code;
        err = (pr == CULSE_HTTP_OK && resp.status_code >= 200 && resp.status_code < 300) ? CULSE_OK : CULSE_ERR_IO;
    }

    culse_conn_close(conn);
    return err;
}

/* The host a webhook URL points at, for log lines: never the path or query, which may carry a secret */
static void url_host_for_log(const char *url, char *out, size_t cap) {
    culse_url_t u;
    if (culse_url_parse(url, &u) == CULSE_OK) {
        culse_strlcpy_clean(out, cap, u.host);
    } else {
        culse_strlcpy(out, cap, "(unusable URL)");
    }
    culse_wipe(&u, sizeof(u));
}

/* One channel's delivery: attempted (configured), ok, and the HTTP status of the answer if one came */
typedef struct {
    bool attempted;
    bool ok;
    int  status;
} chan_result_t;

static void send_telegram(const culse_alert_cfg_t *cfg, const char *message, chan_result_t *r) {
    memset(r, 0, sizeof(*r));
    if (cfg->tg_bot_token[0] == '\0' || cfg->tg_chat_id[0] == '\0') return;
    r->attempted = true;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "chat_id", cfg->tg_chat_id);
    yyjson_mut_obj_add_str(doc, root, "text", message);
    char *body = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (body == NULL) return;
    const char *api = atomic_load(&g_telegram_api);
    char url[320];
    int un = snprintf(url, sizeof(url), "%s/bot%s/sendMessage", api ? api : TELEGRAM_API_DEFAULT, cfg->tg_bot_token);
    if (un > 0 && (size_t)un < sizeof(url)) {
        r->ok = post_json(url, NULL, body, &r->status) == CULSE_OK;
    }
    culse_wipe(url, sizeof(url));
    free(body);
    if (!r->ok) {
        if (r->status > 0) CULSE_LOGW("alerts", "telegram delivery failed: HTTP %d", r->status);
        else CULSE_LOGW("alerts", "telegram delivery failed: no answer");
    }
}

static void send_webhook(const culse_alert_cfg_t *cfg, const char *event_type, const char *node_id,
                         const char *message, int64_t ts, chan_result_t *r) {
    memset(r, 0, sizeof(*r));
    if (cfg->webhook_url[0] == '\0') return;
    r->attempted = true;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) return;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "event", event_type ? event_type : "alert");
    yyjson_mut_obj_add_str(doc, root, "node_id", node_id ? node_id : "");
    yyjson_mut_obj_add_str(doc, root, "message", message);
    yyjson_mut_obj_add_int(doc, root, "ts", ts);
    char *body = yyjson_mut_write(doc, 0, NULL);
    yyjson_mut_doc_free(doc);
    if (body == NULL) return;
    r->ok = post_json(cfg->webhook_url, cfg->webhook_secret, body, &r->status) == CULSE_OK;
    free(body);
    if (!r->ok) {
        char host[160];
        url_host_for_log(cfg->webhook_url, host, sizeof(host));
        if (r->status > 0) CULSE_LOGW("alerts", "webhook delivery to %s failed: HTTP %d", host, r->status);
        else CULSE_LOGW("alerts", "webhook delivery to %s failed: no answer", host);
    }
}

culse_err_t culse_alert_send_sync(const culse_alert_cfg_t *cfg,
                                  const char *event_type,
                                  const char *node_id,
                                  const char *message) {
    if (cfg == NULL || message == NULL) return CULSE_ERR_INVAL;
    chan_result_t tg, wh;
    send_telegram(cfg, message, &tg);
    send_webhook(cfg, event_type, node_id, message, culse_now_utc_sec(), &wh);
    if (!tg.attempted && !wh.attempted) return CULSE_ERR_INVAL;
    return (tg.ok || wh.ok) ? CULSE_OK : CULSE_ERR_IO;
}

/* Room for a mbedTLS handshake under musl (default musl thread stack is 128 KiB) */
static bool start_detached(void *(*fn)(void *), void *arg) {
    pthread_t th;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return false;
    (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, 512U * 1024U);
    bool ok = pthread_create(&th, &attr, fn, arg) == 0;
    pthread_attr_destroy(&attr);
    return ok;
}

/* ---- Queued delivery ---- */

/*
 * Alerts wait in a bounded queue and one worker thread delivers them, the earliest due first. A
 * channel that fails is tried again after ALERT_RETRY_MS (three attempts in all); a channel that
 * went through is not sent twice. The job being delivered keeps its place in the count, so a retry
 * always finds room, and a full queue refuses new alerts instead of dropping old ones.
 */
#define ALERT_ATTEMPTS 3U
static const uint64_t ALERT_RETRY_MS[ALERT_ATTEMPTS - 1U] = { 5000ULL, 30000ULL };

typedef struct {
    culse_alert_cfg_t cfg;
    char              event_type[32];
    char              node_id[32];
    char              message[256];
    int64_t           ts;         /* when the event happened, sent with every attempt */
    bool              tg_pending;
    bool              wh_pending;
    unsigned          attempts;
    uint64_t          due_ms;     /* monotonic */
} alert_job_t;

static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_q_once = PTHREAD_ONCE_INIT;
static pthread_cond_t  g_q_cv;
static clockid_t       g_q_clock = CLOCK_MONOTONIC;
static bool            g_q_cv_ok;
static alert_job_t     g_q[CULSE_ALERT_QUEUE_CAP];
static size_t          g_q_len;
static bool            g_q_busy;        /* a job is out of the queue, being delivered */
static bool            g_q_worker;      /* the worker thread is running */
static bool            g_q_full_logged; /* "queue full" said once until it has room again */

static void q_init(void) {
    pthread_condattr_t a;
    if (pthread_condattr_init(&a) != 0) return;
    if (pthread_condattr_setclock(&a, CLOCK_MONOTONIC) != 0) g_q_clock = CLOCK_REALTIME;
    g_q_cv_ok = pthread_cond_init(&g_q_cv, &a) == 0;
    pthread_condattr_destroy(&a);
}

/* Called with g_q_mu held; returns with it held */
static void q_wait_ms(uint64_t ms) {
    struct timespec ts;
    (void)clock_gettime(g_q_clock, &ts);
    ts.tv_sec += (time_t)(ms / 1000ULL);
    ts.tv_nsec += (long)((ms % 1000ULL) * 1000000ULL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(&g_q_cv, &g_q_mu, &ts);
}

static void deliver(alert_job_t *j) {
    chan_result_t r;
    j->attempts++;
    if (j->tg_pending) {
        send_telegram(&j->cfg, j->message, &r);
        j->tg_pending = !r.ok;
    }
    if (j->wh_pending) {
        send_webhook(&j->cfg, j->event_type, j->node_id, j->message, j->ts, &r);
        j->wh_pending = !r.ok;
    }
}

static void *alert_worker_fn(void *arg) {
    (void)arg;
    alert_job_t job;
    pthread_mutex_lock(&g_q_mu);
    for (;;) {
        if (g_q_len == 0U) {
            (void)pthread_cond_wait(&g_q_cv, &g_q_mu);
            continue;
        }
        size_t pick = 0;
        for (size_t i = 1; i < g_q_len; i++) {
            if (g_q[i].due_ms < g_q[pick].due_ms) pick = i;
        }
        uint64_t now = culse_now_mono_ms();
        if (g_q[pick].due_ms > now) {
            q_wait_ms(g_q[pick].due_ms - now);
            continue;
        }
        job = g_q[pick];
        g_q[pick] = g_q[--g_q_len];
        culse_wipe(&g_q[g_q_len], sizeof(g_q[g_q_len]));
        g_q_busy = true;
        pthread_mutex_unlock(&g_q_mu);

        deliver(&job);

        pthread_mutex_lock(&g_q_mu);
        g_q_busy = false;
        if ((job.tg_pending || job.wh_pending) && job.attempts < ALERT_ATTEMPTS) {
            job.due_ms = culse_now_mono_ms() + ALERT_RETRY_MS[job.attempts - 1U];
            g_q[g_q_len++] = job;
        } else if (job.tg_pending || job.wh_pending) {
            CULSE_LOGW("alerts", "giving up on event=%s node=%s after %u attempts",
                       job.event_type, job.node_id, job.attempts);
        }
        culse_wipe(&job, sizeof(job));
    }
    return NULL;
}

bool culse_alert_dispatch_async(const culse_alert_cfg_t *cfg,
                                const char *event_type,
                                const char *node_id,
                                const char *message) {
    if (cfg == NULL || message == NULL) return false;
    bool tg = cfg->tg_bot_token[0] != '\0' && cfg->tg_chat_id[0] != '\0';
    bool wh = cfg->webhook_url[0] != '\0';
    if (!tg && !wh) return true; /* nowhere to send it: nothing is left to do */

    (void)pthread_once(&g_q_once, q_init);
    pthread_mutex_lock(&g_q_mu);
    if (!g_q_cv_ok) {
        pthread_mutex_unlock(&g_q_mu);
        return false;
    }
    if (!g_q_worker) {
        g_q_worker = start_detached(alert_worker_fn, NULL);
        if (!g_q_worker) {
            pthread_mutex_unlock(&g_q_mu);
            CULSE_LOGE("alerts", "cannot start the alert worker; event=%s is held back",
                       event_type ? event_type : "alert");
            return false;
        }
    }
    if (g_q_len + (g_q_busy ? 1U : 0U) >= CULSE_ALERT_QUEUE_CAP) {
        bool say = !g_q_full_logged;
        g_q_full_logged = true;
        pthread_mutex_unlock(&g_q_mu);
        if (say) {
            CULSE_LOGW("alerts", "alert queue full (%u); new alerts wait until it has room",
                       CULSE_ALERT_QUEUE_CAP);
        }
        return false;
    }
    g_q_full_logged = false;
    alert_job_t *j = &g_q[g_q_len++];
    memset(j, 0, sizeof(*j));
    j->cfg = *cfg;
    if (event_type) (void)snprintf(j->event_type, sizeof(j->event_type), "%s", event_type);
    if (node_id)    (void)snprintf(j->node_id, sizeof(j->node_id), "%s", node_id);
    (void)snprintf(j->message, sizeof(j->message), "%s", message);
    j->ts = culse_now_utc_sec();
    j->tg_pending = tg;
    j->wh_pending = wh;
    j->due_ms = culse_now_mono_ms();
    (void)pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    return true;
}

/* ---- Test message with an outcome ---- */

struct culse_alert_test {
    pthread_mutex_t           lock;
    unsigned                  refs; /* the owner and the worker hold one each */
    culse_alert_cfg_t         cfg;
    culse_alert_test_status_t st;
};

const char *culse_alert_test_state_str(culse_alert_test_state_t st) {
    switch (st) {
        case CULSE_ALERT_TEST_RUNNING: return "running";
        case CULSE_ALERT_TEST_OK:      return "ok";
        case CULSE_ALERT_TEST_ERROR:   return "error";
        case CULSE_ALERT_TEST_IDLE:
        default:                       return "idle";
    }
}

static void alert_test_unref(culse_alert_test_t *t) {
    pthread_mutex_lock(&t->lock);
    bool last = (--t->refs == 0U);
    pthread_mutex_unlock(&t->lock);
    if (last) {
        pthread_mutex_destroy(&t->lock);
        culse_wipe(t, sizeof(*t));
        free(t);
    }
}

/* The first failure, in the order the channels are tried; empty when every attempted one succeeded */
static void first_failure(const char *name, const chan_result_t *r, char *err, size_t cap) {
    if (err[0] != '\0' || !r->attempted || r->ok) return;
    if (r->status > 0) (void)snprintf(err, cap, "%s_http_%d", name, r->status);
    else (void)snprintf(err, cap, "%s_failed", name);
}

static void *alert_test_thread_fn(void *arg) {
    culse_alert_test_t *t = (culse_alert_test_t *)arg;
    static const char msg[] = "[culse] Test alert notification";
    chan_result_t tg, wh;
    send_telegram(&t->cfg, msg, &tg);
    send_webhook(&t->cfg, "test", "hub", msg, culse_now_utc_sec(), &wh);
    char err[sizeof(t->st.error)] = "";
    first_failure("telegram", &tg, err, sizeof(err));
    first_failure("webhook", &wh, err, sizeof(err));

    pthread_mutex_lock(&t->lock);
    t->st.state = (err[0] == '\0') ? CULSE_ALERT_TEST_OK : CULSE_ALERT_TEST_ERROR;
    memcpy(t->st.error, err, sizeof(err));
    pthread_mutex_unlock(&t->lock);
    alert_test_unref(t);
    return NULL;
}

culse_err_t culse_alert_test_start(const culse_alert_cfg_t *cfg, culse_alert_test_t **out) {
    if (out == NULL) return CULSE_ERR_INVAL;
    *out = NULL;
    if (!culse_alert_cfg_has_channel(cfg)) return CULSE_ERR_INVAL;
    culse_alert_test_t *t = calloc(1U, sizeof(*t));
    if (t == NULL) return CULSE_ERR_NOMEM;
    if (pthread_mutex_init(&t->lock, NULL) != 0) {
        free(t);
        return CULSE_ERR_NOMEM;
    }
    t->cfg = *cfg;
    t->st.state = CULSE_ALERT_TEST_RUNNING;
    t->refs = 2U;
    if (!start_detached(alert_test_thread_fn, t)) {
        pthread_mutex_destroy(&t->lock);
        culse_wipe(t, sizeof(*t));
        free(t);
        return CULSE_ERR_IO;
    }
    *out = t;
    return CULSE_OK;
}

void culse_alert_test_status(culse_alert_test_t *t, culse_alert_test_status_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (t == NULL) return;
    pthread_mutex_lock(&t->lock);
    *out = t->st;
    pthread_mutex_unlock(&t->lock);
}

void culse_alert_test_release(culse_alert_test_t *t) {
    if (t != NULL) alert_test_unref(t);
}
