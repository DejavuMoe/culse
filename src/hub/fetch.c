#include "culse/fetch.h"
#include "culse/http.h"
#include "culse/net.h"
#include "culse/version.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * The shared HTTP head parser is sized for the hub's own small requests (256-byte paths, 8 KiB
 * heads, 32 headers). Download mirrors answer with signed redirect URLs and long header lists, so
 * this module keeps its own request target and scans only the response headers it needs.
 */
#define FETCH_TARGET_MAX  4096U
#define FETCH_HEAD_MAX    32768U
#define FETCH_IO_BUF      (128U * 1024U) /* also the tail window searched for the metadata marker */

static const uint8_t k_mmdb_marker[] = {
    0xab, 0xcd, 0xef, 'M', 'a', 'x', 'M', 'i', 'n', 'd', '.', 'c', 'o', 'm'
};

typedef struct {
    bool     tls;
    char     host[128];
    uint16_t port;
    char     target[FETCH_TARGET_MAX]; /* path and query; always starts with '/' */
} fetch_loc_t;

struct culse_fetch {
    pthread_mutex_t      lock;
    unsigned             refs;   /* the owner and the worker hold one each */
    bool                 cancel;
    culse_fetch_status_t st;
    char                 url[CULSE_FETCH_URL_MAX];
    char                 dest[288];
    char                 part[296];
};

enum { BODY_LEN, BODY_CHUNKED, BODY_CLOSE };
enum { CH_SIZE, CH_EXT, CH_DATA, CH_DATA_END, CH_TRAILER };

typedef struct {
    int      mode;
    int      cst;
    uint64_t left;
    bool     digit;
    size_t   tline;
    bool     done;
} body_dec_t;

/* Worker scratch space, kept on the heap so the thread needs no large stack. */
typedef struct {
    culse_fetch_t *f;
    int            fd;
    uint64_t       deadline_ms;
    uint64_t       received;
    const char    *err;
    char           errbuf[48];
    fetch_loc_t    cur;
    fetch_loc_t    next;
    char           text[FETCH_TARGET_MAX + 512U]; /* request head, then the Location value */
    char           head[FETCH_HEAD_MAX];
    uint8_t        io[FETCH_IO_BUF];
} fetch_run_t;

const char *culse_fetch_state_str(culse_fetch_state_t st) {
    switch (st) {
        case CULSE_FETCH_RUNNING: return "running";
        case CULSE_FETCH_DONE:    return "done";
        case CULSE_FETCH_ERROR:   return "error";
        case CULSE_FETCH_IDLE:
        default:                  return "idle";
    }
}

/* A URL goes into a request line and a Host header verbatim: no blanks, controls or raw 8-bit. */
static bool url_chars_ok(const char *s) {
    for (; *s != '\0'; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch <= 0x20U || ch >= 0x7fU) return false;
    }
    return true;
}

/* rest is what follows the authority: "", "/path?query", "?query" or "#fragment". */
static culse_err_t loc_set_target(fetch_loc_t *loc, const char *rest) {
    size_t n = strcspn(rest, "#");
    size_t off = 0;
    if (n == 0U || rest[0] != '/') loc->target[off++] = '/';
    if (off + n >= sizeof(loc->target)) return CULSE_ERR_LIMIT;
    memcpy(loc->target + off, rest, n);
    loc->target[off + n] = '\0';
    return CULSE_OK;
}

static culse_err_t loc_from_url(const char *url, fetch_loc_t *out) {
    if (url == NULL || !url_chars_ok(url)) return CULSE_ERR_INVAL;
    const char *sep = strstr(url, "://");
    if (sep == NULL) return CULSE_ERR_INVAL;
    const char *authority = sep + 3;
    size_t alen = strcspn(authority, "/?#");
    size_t olen = (size_t)(authority - url) + alen;

    /* The shared URL parser resolves scheme, host and port; the long target stays here. */
    char origin[192];
    if (alen == 0U || olen + 2U > sizeof(origin)) return CULSE_ERR_INVAL;
    memcpy(origin, url, olen);
    origin[olen] = '/';
    origin[olen + 1U] = '\0';

    culse_url_t u;
    if (culse_url_parse(origin, &u) != CULSE_OK) return CULSE_ERR_INVAL;
    if (strcmp(u.scheme, "http") != 0 && strcmp(u.scheme, "https") != 0) return CULSE_ERR_INVAL;

    memset(out, 0, sizeof(*out));
    out->tls = u.is_tls;
    out->port = u.port;
    memcpy(out->host, u.host, sizeof(out->host));
    return loc_set_target(out, authority + alen);
}

/* Resolves a Location header against the request that produced it. */
static culse_err_t loc_redirect(const fetch_loc_t *cur, const char *location,
                                char *scratch, size_t scratch_cap, fetch_loc_t *next) {
    if (location[0] == '\0' || !url_chars_ok(location)) return CULSE_ERR_INVAL;

    const char *sep = strstr(location, "://");
    if (sep != NULL && strcspn(location, "/?#") == (size_t)(sep - location) + 1U) {
        return loc_from_url(location, next);
    }
    if (location[0] == '/' && location[1] == '/') {
        int n = snprintf(scratch, scratch_cap, "%s:%s", cur->tls ? "https" : "http", location);
        if (n < 0 || (size_t)n >= scratch_cap) return CULSE_ERR_LIMIT;
        return loc_from_url(scratch, next);
    }

    *next = *cur;
    if (location[0] == '/') return loc_set_target(next, location);

    /* Relative reference: keep the directory (or, for "?query", the whole path) of the request. */
    size_t path_len = strcspn(cur->target, "?");
    size_t keep = path_len;
    if (location[0] != '?') {
        while (keep > 0U && cur->target[keep - 1U] != '/') keep--;
    }
    int n = snprintf(scratch, scratch_cap, "%.*s%s", (int)keep, cur->target, location);
    if (n < 0 || (size_t)n >= scratch_cap) return CULSE_ERR_LIMIT;
    return loc_set_target(next, scratch);
}

culse_err_t culse_fetch_url_check(const char *url) {
    if (url == NULL || url[0] == '\0' || strlen(url) >= CULSE_FETCH_URL_MAX) return CULSE_ERR_INVAL;
    fetch_loc_t *loc = malloc(sizeof(*loc));
    if (loc == NULL) return CULSE_ERR_NOMEM;
    culse_err_t err = loc_from_url(url, loc);
    bool tls = (err == CULSE_OK) && loc->tls;
    free(loc);
    if (err != CULSE_OK) return CULSE_ERR_INVAL;
#if !CULSE_HAVE_MBEDTLS
    if (tls) return CULSE_ERR_UNSUPPORTED;
#else
    (void)tls;
#endif
    return CULSE_OK;
}

static void fetch_unref(culse_fetch_t *f) {
    pthread_mutex_lock(&f->lock);
    bool last = (--f->refs == 0U);
    pthread_mutex_unlock(&f->lock);
    if (last) {
        pthread_mutex_destroy(&f->lock);
        free(f);
    }
}

static bool run_fail(fetch_run_t *r, const char *code) {
    if (r->err == NULL) r->err = code;
    return false;
}

/* Appends body bytes to the .part file and publishes progress; false once the transfer must stop. */
static bool sink(fetch_run_t *r, const uint8_t *p, size_t n) {
    if (n == 0U) return true;
    if (r->received + (uint64_t)n > CULSE_FETCH_MAX_BYTES) return run_fail(r, "too_large");
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(r->fd, p + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return run_fail(r, "write_failed");
        off += (size_t)w;
    }
    r->received += (uint64_t)n;

    pthread_mutex_lock(&r->f->lock);
    r->f->st.received = r->received;
    bool cancel = r->f->cancel;
    pthread_mutex_unlock(&r->f->lock);
    if (cancel) return run_fail(r, "cancelled");
    if (culse_now_mono_ms() > r->deadline_ms) return run_fail(r, "timeout");
    return true;
}

static bool chunk_size_line_done(fetch_run_t *r, body_dec_t *d) {
    if (!d->digit) return run_fail(r, "bad_response");
    d->digit = false;
    d->tline = 0U;
    d->cst = (d->left == 0ULL) ? CH_TRAILER : CH_DATA;
    return true;
}

static bool body_feed(fetch_run_t *r, body_dec_t *d, const uint8_t *p, size_t n) {
    if (d->mode == BODY_CLOSE) return sink(r, p, n);
    if (d->mode == BODY_LEN) {
        size_t take = ((uint64_t)n > d->left) ? (size_t)d->left : n;
        if (!sink(r, p, take)) return false;
        d->left -= (uint64_t)take;
        if (d->left == 0ULL) d->done = true;
        return true;
    }

    size_t i = 0;
    while (i < n && !d->done) {
        uint8_t ch = p[i];
        switch (d->cst) {
            case CH_SIZE:
                if (isxdigit(ch)) {
                    if (d->left > (CULSE_FETCH_MAX_BYTES >> 4)) return run_fail(r, "too_large");
                    unsigned v = isdigit(ch) ? (unsigned)(ch - '0') : (unsigned)(tolower(ch) - 'a') + 10U;
                    d->left = (d->left << 4) | (uint64_t)v;
                    d->digit = true;
                } else if (ch == '\n') {
                    if (!chunk_size_line_done(r, d)) return false;
                } else if (ch == ';' || ch == ' ' || ch == '\t') {
                    d->cst = CH_EXT;
                } else if (ch != '\r') {
                    return run_fail(r, "bad_response");
                }
                i++;
                break;
            case CH_EXT:
                if (ch == '\n' && !chunk_size_line_done(r, d)) return false;
                i++;
                break;
            case CH_DATA: {
                size_t take = ((uint64_t)(n - i) > d->left) ? (size_t)d->left : (n - i);
                if (!sink(r, p + i, take)) return false;
                d->left -= (uint64_t)take;
                i += take;
                if (d->left == 0ULL) d->cst = CH_DATA_END;
                break;
            }
            case CH_DATA_END:
                if (ch == '\n') d->cst = CH_SIZE;
                else if (ch != '\r') return run_fail(r, "bad_response");
                i++;
                break;
            case CH_TRAILER:
            default:
                if (ch == '\n') {
                    if (d->tline == 0U) d->done = true;
                    d->tline = 0U;
                } else if (ch != '\r') {
                    d->tline++;
                }
                i++;
                break;
        }
    }
    return true;
}

static bool name_is(const char *p, size_t n, const char *lit) {
    if (n != strlen(lit)) return false;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)p[i]) != lit[i]) return false;
    }
    return true;
}

static bool slice_has_ci(const char *p, size_t n, const char *lit) {
    size_t ll = strlen(lit);
    for (size_t i = 0; i + ll <= n; i++) {
        size_t k = 0;
        while (k < ll && tolower((unsigned char)p[i + k]) == lit[k]) k++;
        if (k == ll) return true;
    }
    return false;
}

static size_t find_head_end(const char *buf, size_t len) {
    for (size_t i = 0; i + 3U < len; i++) {
        if (buf[i] == '\r' && buf[i + 1U] == '\n' && buf[i + 2U] == '\r' && buf[i + 3U] == '\n') {
            return i + 4U;
        }
    }
    return 0U;
}

static bool run_stopped(fetch_run_t *r) {
    pthread_mutex_lock(&r->f->lock);
    bool cancel = r->f->cancel;
    pthread_mutex_unlock(&r->f->lock);
    if (cancel) return !run_fail(r, "cancelled");
    if (culse_now_mono_ms() > r->deadline_ms) return !run_fail(r, "timeout");
    return false;
}

/* One request. Returns 0 when the body is stored, 1 when r->next holds a redirect, -1 on failure. */
static int fetch_hop(fetch_run_t *r) {
    const fetch_loc_t *loc = &r->cur;
    culse_conn_t *conn = NULL;
    int rc = -1;

    culse_err_t cerr = culse_conn_connect(loc->host, loc->port, loc->tls, CULSE_FETCH_IO_TIMEOUT_MS, &conn);
    if (cerr != CULSE_OK) {
        (void)run_fail(r, cerr == CULSE_ERR_UNSUPPORTED ? "https_unsupported"
                        : cerr == CULSE_ERR_AUTH ? "tls_failed" : "connect_failed");
        return -1;
    }

    bool v6 = strchr(loc->host, ':') != NULL;
    bool std_port = loc->port == (loc->tls ? 443U : 80U);
    char port_sfx[16] = "";
    if (!std_port) (void)snprintf(port_sfx, sizeof(port_sfx), ":%u", (unsigned)loc->port);
    int rn = snprintf(r->text, sizeof(r->text),
                      "GET %s HTTP/1.1\r\n"
                      "Host: %s%s%s%s\r\n"
                      "User-Agent: " CULSE_USER_AGENT "\r\n"
                      "Accept: */*\r\n"
                      "Accept-Encoding: identity\r\n"
                      "Connection: close\r\n\r\n",
                      loc->target, v6 ? "[" : "", loc->host, v6 ? "]" : "", port_sfx);
    if (rn < 0 || (size_t)rn >= sizeof(r->text)) { (void)run_fail(r, "invalid_url"); goto out; }
    if (culse_conn_write_all(conn, (const uint8_t *)r->text, (size_t)rn) != CULSE_OK) {
        (void)run_fail(r, "send_failed");
        goto out;
    }

    size_t have = 0, head_len = 0;
    while (head_len == 0U) {
        if (run_stopped(r)) goto out;
        if (have >= sizeof(r->head)) { (void)run_fail(r, "bad_response"); goto out; }
        errno = 0;
        ssize_t n = culse_conn_read(conn, (uint8_t *)r->head + have, sizeof(r->head) - have);
        if (n <= 0) {
            (void)run_fail(r, (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) ? "timeout" : "bad_response");
            goto out;
        }
        have += (size_t)n;
        head_len = find_head_end(r->head, have);
    }

    const char *h = r->head;
    if (head_len < 14U || memcmp(h, "HTTP/1.", 7U) != 0 || h[8] != ' ' ||
        !isdigit((unsigned char)h[9]) || !isdigit((unsigned char)h[10]) || !isdigit((unsigned char)h[11])) {
        (void)run_fail(r, "bad_response");
        goto out;
    }
    int status = (h[9] - '0') * 100 + (h[10] - '0') * 10 + (h[11] - '0');

    bool has_len = false, chunked = false, has_loc = false;
    uint64_t clen = 0ULL;
    const char *end = h + head_len;
    const char *p = memchr(h, '\n', head_len);
    p = (p != NULL) ? p + 1 : end;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == NULL) break;
        const char *le = (eol > p && eol[-1] == '\r') ? eol - 1 : eol;
        if (le == p) break;
        const char *colon = memchr(p, ':', (size_t)(le - p));
        if (colon != NULL) {
            const char *v = colon + 1;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            const char *ve = le;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            size_t nl = (size_t)(colon - p), vl = (size_t)(ve - v);
            if (name_is(p, nl, "location")) {
                if (vl >= sizeof(r->text)) { (void)run_fail(r, "bad_redirect"); goto out; }
                memcpy(r->text, v, vl);
                r->text[vl] = '\0';
                has_loc = true;
            } else if (name_is(p, nl, "content-length")) {
                if (vl == 0U || vl > 19U) { (void)run_fail(r, "bad_response"); goto out; }
                clen = 0ULL;
                for (size_t i = 0; i < vl; i++) {
                    if (!isdigit((unsigned char)v[i])) { (void)run_fail(r, "bad_response"); goto out; }
                    clen = clen * 10ULL + (uint64_t)(v[i] - '0');
                }
                has_len = true;
            } else if (name_is(p, nl, "transfer-encoding")) {
                chunked = slice_has_ci(v, vl, "chunked");
            }
        }
        p = eol + 1;
    }

    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        /* The Location text sits in r->text, so the resolver gets the I/O buffer as scratch. */
        if (!has_loc || loc_redirect(&r->cur, r->text, (char *)r->io, sizeof(r->io), &r->next) != CULSE_OK) {
            (void)run_fail(r, "bad_redirect");
        } else if (r->cur.tls && !r->next.tls) {
            (void)run_fail(r, "insecure_redirect");
        } else {
            rc = 1;
        }
        goto out;
    }
    if (status != 200) {
        (void)snprintf(r->errbuf, sizeof(r->errbuf), "http_%d", status);
        (void)run_fail(r, r->errbuf);
        goto out;
    }

    body_dec_t dec;
    memset(&dec, 0, sizeof(dec));
    if (chunked) {
        dec.mode = BODY_CHUNKED;
        dec.cst = CH_SIZE;
    } else if (has_len) {
        if (clen > CULSE_FETCH_MAX_BYTES) { (void)run_fail(r, "too_large"); goto out; }
        dec.mode = BODY_LEN;
        dec.left = clen;
        dec.done = (clen == 0ULL);
    } else {
        dec.mode = BODY_CLOSE;
    }

    pthread_mutex_lock(&r->f->lock);
    r->f->st.total = (dec.mode == BODY_LEN) ? clen : 0ULL;
    pthread_mutex_unlock(&r->f->lock);

    r->fd = open(r->f->part, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (r->fd < 0) { (void)run_fail(r, "write_failed"); goto out; }

    if (have > head_len && !body_feed(r, &dec, (const uint8_t *)r->head + head_len, have - head_len)) goto out;
    while (!dec.done) {
        if (run_stopped(r)) goto out;
        errno = 0;
        ssize_t n = culse_conn_read(conn, r->io, sizeof(r->io));
        if (n > 0) {
            if (!body_feed(r, &dec, r->io, (size_t)n)) goto out;
            continue;
        }
        /* A body delimited by connection close ends here; the marker check catches a short one. */
        if (dec.mode == BODY_CLOSE && (n == 0 || loc->tls)) break;
        (void)run_fail(r, n == 0 ? "truncated"
                        : (errno == EAGAIN || errno == EWOULDBLOCK) ? "timeout" : "read_failed");
        goto out;
    }
    rc = 0;

out:
    culse_conn_close(conn);
    return rc;
}

/* MaxMind readers locate the metadata by this marker within the last 128 KiB of the file. */
static bool part_has_marker(fetch_run_t *r) {
    uint64_t size = r->received;
    size_t win = (size > (uint64_t)sizeof(r->io)) ? sizeof(r->io) : (size_t)size;
    if (win < sizeof(k_mmdb_marker)) return false;
    off_t start = (off_t)(size - (uint64_t)win);
    size_t got = 0;
    while (got < win) {
        size_t rem = win - got;
        if (rem > sizeof(r->io) || got > sizeof(r->io) - rem) return false;
        ssize_t n = pread(r->fd, r->io + got, rem, start + (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || (size_t)n > rem) return false;
        got += (size_t)n;
    }
    for (size_t i = win - sizeof(k_mmdb_marker) + 1U; i-- > 0U;) {
        if (memcmp(r->io + i, k_mmdb_marker, sizeof(k_mmdb_marker)) == 0) return true;
    }
    return false;
}

static void sync_parent_dir(const char *path) {
    char dir[288];
    const char *slash = strrchr(path, '/');
    size_t n = (slash != NULL) ? (size_t)(slash - path) : 0U;
    if (n >= sizeof(dir)) return;
    if (slash == NULL) { dir[0] = '.'; n = 1U; }
    else if (n == 0U) { dir[0] = '/'; n = 1U; }
    else memcpy(dir, path, n);
    dir[n] = '\0';
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)fsync(dfd);
        close(dfd);
    }
}

static void *fetch_thread_fn(void *arg) {
    culse_fetch_t *f = arg;
    const char *err = NULL;
    char errbuf[sizeof(f->st.error)] = "";

    fetch_run_t *r = calloc(1U, sizeof(*r));
    if (r == NULL) {
        err = "out_of_memory";
    } else {
        r->f = f;
        r->fd = -1;
        r->deadline_ms = culse_now_mono_ms() + (uint64_t)CULSE_FETCH_DEADLINE_SEC * 1000ULL;

        bool stored = false;
        if (loc_from_url(f->url, &r->cur) != CULSE_OK) {
            (void)run_fail(r, "invalid_url");
        } else {
            for (unsigned redirects = 0;; redirects++) {
                int rc = fetch_hop(r);
                if (rc == 0) { stored = true; break; }
                if (rc < 0) break;
                if (redirects >= CULSE_FETCH_MAX_REDIRECTS) { (void)run_fail(r, "too_many_redirects"); break; }
                r->cur = r->next;
            }
        }

        bool ok = stored;
        if (ok && !part_has_marker(r)) ok = run_fail(r, "not_mmdb");
        if (ok && fsync(r->fd) != 0) ok = run_fail(r, "write_failed");
        if (r->fd >= 0) {
            if (close(r->fd) != 0 && ok) ok = run_fail(r, "write_failed");
            r->fd = -1;
        }
        if (ok && rename(f->part, f->dest) != 0) ok = run_fail(r, "write_failed");
        if (ok) {
            sync_parent_dir(f->dest);
        } else {
            (void)unlink(f->part);
            (void)snprintf(errbuf, sizeof(errbuf), "%s", r->err != NULL ? r->err : "failed");
            err = errbuf;
        }
        free(r);
    }

    pthread_mutex_lock(&f->lock);
    if (err != NULL) {
        f->st.state = CULSE_FETCH_ERROR;
        (void)snprintf(f->st.error, sizeof(f->st.error), "%s", err);
    } else {
        f->st.state = CULSE_FETCH_DONE;
        if (f->st.total == 0ULL) f->st.total = f->st.received;
    }
    pthread_mutex_unlock(&f->lock);
    if (err != NULL) CULSE_LOGW("fetch", "mmdb download failed: %s", err);
    fetch_unref(f);
    return NULL;
}

culse_err_t culse_fetch_start(const char *url, const char *dest_path, culse_fetch_t **out) {
    if (out == NULL || dest_path == NULL || dest_path[0] == '\0') return CULSE_ERR_INVAL;
    *out = NULL;
    culse_err_t err = culse_fetch_url_check(url);
    if (err != CULSE_OK) return err;

    culse_fetch_t *f = calloc(1U, sizeof(*f));
    if (f == NULL) return CULSE_ERR_NOMEM;
    int dn = snprintf(f->dest, sizeof(f->dest), "%s", dest_path);
    int pn = snprintf(f->part, sizeof(f->part), "%s.part", dest_path);
    if (dn < 0 || (size_t)dn >= sizeof(f->dest) || pn < 0 || (size_t)pn >= sizeof(f->part)) {
        free(f);
        return CULSE_ERR_LIMIT;
    }
    (void)snprintf(f->url, sizeof(f->url), "%s", url);
    if (pthread_mutex_init(&f->lock, NULL) != 0) {
        free(f);
        return CULSE_ERR_IO;
    }
    f->refs = 2U;
    f->st.state = CULSE_FETCH_RUNNING;

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, 512U * 1024U); /* room for a TLS handshake under musl */
    int trc = pthread_create(&th, &attr, fetch_thread_fn, f);
    pthread_attr_destroy(&attr);
    if (trc != 0) {
        pthread_mutex_destroy(&f->lock);
        free(f);
        return CULSE_ERR_IO;
    }
    *out = f;
    return CULSE_OK;
}

void culse_fetch_status(culse_fetch_t *f, culse_fetch_status_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (f == NULL) return;
    pthread_mutex_lock(&f->lock);
    *out = f->st;
    pthread_mutex_unlock(&f->lock);
}

const char *culse_fetch_url(const culse_fetch_t *f) {
    return f != NULL ? f->url : "";
}

const char *culse_fetch_dest(const culse_fetch_t *f) {
    return f != NULL ? f->dest : "";
}

void culse_fetch_release(culse_fetch_t *f) {
    if (f == NULL) return;
    pthread_mutex_lock(&f->lock);
    f->cancel = true;
    pthread_mutex_unlock(&f->lock);
    fetch_unref(f);
}
