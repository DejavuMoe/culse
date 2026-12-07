#include "culse/tcping.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_mono_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

void culse_tcping_init(culse_tcping_sched_t *s) {
    if (s != NULL) {
        memset(s, 0, sizeof(*s));
    }
}

void culse_tcping_update_config(culse_tcping_sched_t *s, const culse_msg_ping_config_t *cfg) {
    if (s == NULL || cfg == NULL) return;
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    if (s->cfg.count > CULSE_MAX_PING_TARGETS) {
        s->cfg.count = CULSE_MAX_PING_TARGETS;
    }
    /* Schedule immediate probe on next tick */
    for (uint8_t i = 0; i < s->cfg.count; i++) {
        s->next_due_ms[i] = 0ULL;
    }
}

static bool is_self_connect(int fd) {
    struct sockaddr_storage local_a, peer_a;
    socklen_t llen = sizeof(local_a), plen = sizeof(peer_a);
    if (getsockname(fd, (struct sockaddr *)&local_a, &llen) != 0 ||
        getpeername(fd, (struct sockaddr *)&peer_a, &plen) != 0) {
        return true;
    }
    if (local_a.ss_family != peer_a.ss_family) return false;
    if (local_a.ss_family == AF_INET) {
        const struct sockaddr_in *l4 = (const struct sockaddr_in *)&local_a;
        const struct sockaddr_in *p4 = (const struct sockaddr_in *)&peer_a;
        return l4->sin_port == p4->sin_port && l4->sin_addr.s_addr == p4->sin_addr.s_addr;
    }
    if (local_a.ss_family == AF_INET6) {
        const struct sockaddr_in6 *l6 = (const struct sockaddr_in6 *)&local_a;
        const struct sockaddr_in6 *p6 = (const struct sockaddr_in6 *)&peer_a;
        return l6->sin6_port == p6->sin6_port &&
               memcmp(&l6->sin6_addr, &p6->sin6_addr, sizeof(l6->sin6_addr)) == 0;
    }
    return false;
}

bool culse_tcping_probe(const char *host, uint16_t port, uint32_t timeout_ms, uint32_t *out_rtt_us) {
    if (out_rtt_us != NULL) *out_rtt_us = 0U;
    if (host == NULL || host[0] == '\0' || port == 0U) return false;
    if (timeout_ms == 0U) timeout_ms = 3000U;

    char port_str[16];
    (void)snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || res == NULL) {
        return false;
    }

    bool ok = false;
    uint64_t deadline_ms = culse_now_mono_ms() + (uint64_t)timeout_ms;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        uint64_t now_ms = culse_now_mono_ms();
        if (now_ms >= deadline_ms) break;
        uint32_t rem_ms = (uint32_t)(deadline_ms - now_ms);
        if (rem_ms == 0U) break;

        int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;

        uint64_t t0 = now_mono_us();
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0 && !is_self_connect(fd)) {
            uint64_t dt = now_mono_us() - t0;
            if (out_rtt_us != NULL) *out_rtt_us = (uint32_t)(dt > UINT32_MAX ? UINT32_MAX : dt);
            close(fd);
            ok = true;
            break;
        }
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, (int)rem_ms);
            if (pr > 0 && (pfd.revents & POLLOUT) != 0 &&
                (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 &&
                    so_err == 0 &&
                    !is_self_connect(fd)) {
                    uint64_t dt = now_mono_us() - t0;
                    if (out_rtt_us != NULL) *out_rtt_us = (uint32_t)(dt > UINT32_MAX ? UINT32_MAX : dt);
                    close(fd);
                    ok = true;
                    break;
                }
            }
        }
        close(fd);
    }

    freeaddrinfo(res);
    return ok;
}

bool culse_tcping_tick(culse_tcping_sched_t *s, uint64_t now_ms, culse_msg_ping_result_t *out_res) {
    if (s == NULL || out_res == NULL || s->cfg.count == 0U) return false;
    memset(out_res, 0, sizeof(*out_res));

    for (uint8_t i = 0; i < s->cfg.count && out_res->count < CULSE_MAX_PING_TARGETS; i++) {
        if (now_ms < s->next_due_ms[i]) continue;

        const culse_ping_target_wire_t *t = &s->cfg.items[i];
        uint32_t rtt_us = 0;
        bool ok = culse_tcping_probe(t->host, t->port, 2500U, &rtt_us);

        culse_ping_sample_t *dst = &out_res->items[out_res->count++];
        dst->target_id = t->target_id;
        dst->rtt_us = ok ? rtt_us : 0U;
        dst->ok = ok ? 1U : 0U;

        uint64_t iv_ms = (uint64_t)(t->interval_sec > 0U ? t->interval_sec : 30U) * 1000ULL;
        s->next_due_ms[i] = culse_now_mono_ms() + iv_ms;
    }

    return out_res->count > 0U;
}

static void merge_ping_sample(culse_msg_ping_result_t *dst, const culse_ping_sample_t *s) {
    for (uint8_t i = 0; i < dst->count; i++) {
        if (dst->items[i].target_id == s->target_id) {
            dst->items[i] = *s;
            return;
        }
    }
    if (dst->count < CULSE_MAX_PING_TARGETS) {
        dst->items[dst->count++] = *s;
    }
}

static void *tcping_worker_fn(void *arg) {
    culse_tcping_worker_t *w = (culse_tcping_worker_t *)arg;
    culse_tcping_sched_t sched;
    culse_tcping_init(&sched);
    uint32_t seen_gen = 0U;

    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (w->state != CULSE_TCPING_STOPPING && w->cfg_gen == seen_gen && sched.cfg.count == 0U) {
            w->state = CULSE_TCPING_IDLE;
            pthread_cond_wait(&w->cv, &w->mu);
        }
        if (w->state == CULSE_TCPING_STOPPING) {
            pthread_mutex_unlock(&w->mu);
            break;
        }
        w->state = CULSE_TCPING_RUNNING;
        if (w->cfg_gen != seen_gen) {
            culse_tcping_update_config(&sched, &w->cfg);
            seen_gen = w->cfg_gen;
        }
        pthread_mutex_unlock(&w->mu);
        if (sched.cfg.count == 0U) continue;

        uint64_t now = culse_now_mono_ms();
        uint64_t soonest_ms = now + 60000ULL;
        bool ran_any = false;

        for (uint8_t i = 0; i < sched.cfg.count; i++) {
            pthread_mutex_lock(&w->mu);
            bool abort_pass = (w->state == CULSE_TCPING_STOPPING) || (w->cfg_gen != seen_gen);
            pthread_mutex_unlock(&w->mu);
            if (abort_pass) break;

            now = culse_now_mono_ms();
            if (now < sched.next_due_ms[i]) {
                if (sched.next_due_ms[i] < soonest_ms) soonest_ms = sched.next_due_ms[i];
                continue;
            }

            const culse_ping_target_wire_t *t = &sched.cfg.items[i];
            uint32_t rtt_us = 0;
            bool ok = culse_tcping_probe(t->host, t->port, 2500U, &rtt_us);
            ran_any = true;

            culse_ping_sample_t sample;
            sample.target_id = t->target_id;
            sample.rtt_us = ok ? rtt_us : 0U;
            sample.ok = ok ? 1U : 0U;

            uint64_t iv_ms = (uint64_t)(t->interval_sec > 0U ? t->interval_sec : 30U) * 1000ULL;
            sched.next_due_ms[i] = culse_now_mono_ms() + iv_ms;

            pthread_mutex_lock(&w->mu);
            if (w->state != CULSE_TCPING_STOPPING && w->cfg_gen == seen_gen) {
                merge_ping_sample(&w->result, &sample);
                w->has_result = true;
            }
            pthread_mutex_unlock(&w->mu);
        }

        if (!ran_any) {
            struct timespec ts;
            if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
                now = culse_now_mono_ms();
                uint64_t wait_ms = (soonest_ms > now) ? (soonest_ms - now) : 50ULL;
                if (wait_ms < 50ULL) wait_ms = 50ULL;
                if (wait_ms > 60000ULL) wait_ms = 60000ULL;
                ts.tv_sec += (time_t)(wait_ms / 1000ULL);
                ts.tv_nsec += (long)((wait_ms % 1000ULL) * 1000000ULL);
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec += ts.tv_nsec / 1000000000L;
                    ts.tv_nsec %= 1000000000L;
                }
                pthread_mutex_lock(&w->mu);
                if (w->state != CULSE_TCPING_STOPPING && w->cfg_gen == seen_gen) {
                    (void)pthread_cond_timedwait(&w->cv, &w->mu, &ts);
                }
                pthread_mutex_unlock(&w->mu);
            }
        }
    }
    return NULL;
}

bool culse_tcping_worker_start(culse_tcping_worker_t *w) {
    if (w == NULL) return false;
    memset(w, 0, sizeof(*w));
    if (pthread_mutex_init(&w->mu, NULL) != 0) return false;

    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) != 0) {
        pthread_mutex_destroy(&w->mu);
        return false;
    }
    (void)pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    int crc = pthread_cond_init(&w->cv, &cattr);
    pthread_condattr_destroy(&cattr);
    if (crc != 0) {
        pthread_mutex_destroy(&w->mu);
        return false;
    }

    w->state = CULSE_TCPING_IDLE;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 256U * 1024U);
    int rc = pthread_create(&w->th, &attr, tcping_worker_fn, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        w->state = CULSE_TCPING_STOPPED;
        pthread_cond_destroy(&w->cv);
        pthread_mutex_destroy(&w->mu);
        return false;
    }
    w->initialized = true;
    return true;
}

void culse_tcping_worker_set_config(culse_tcping_worker_t *w, const culse_msg_ping_config_t *cfg) {
    if (w == NULL || !w->initialized || cfg == NULL) return;
    pthread_mutex_lock(&w->mu);
    if (w->state != CULSE_TCPING_STOPPING && w->state != CULSE_TCPING_STOPPED) {
        w->cfg = *cfg;
        if (w->cfg.count > CULSE_MAX_PING_TARGETS) w->cfg.count = CULSE_MAX_PING_TARGETS;
        w->cfg_gen++;
        memset(&w->result, 0, sizeof(w->result));
        w->has_result = false;
        pthread_cond_signal(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
}

bool culse_tcping_worker_take(culse_tcping_worker_t *w, culse_msg_ping_result_t *out_res) {
    if (w == NULL || !w->initialized || out_res == NULL) return false;
    pthread_mutex_lock(&w->mu);
    if (!w->has_result || w->result.count == 0U) {
        pthread_mutex_unlock(&w->mu);
        return false;
    }
    *out_res = w->result;
    memset(&w->result, 0, sizeof(w->result));
    w->has_result = false;
    pthread_mutex_unlock(&w->mu);
    return true;
}

void culse_tcping_worker_stop(culse_tcping_worker_t *w) {
    if (w == NULL || !w->initialized) return;
    pthread_mutex_lock(&w->mu);
    w->state = CULSE_TCPING_STOPPING;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    (void)pthread_join(w->th, NULL);
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
    w->state = CULSE_TCPING_STOPPED;
    w->initialized = false;
}
