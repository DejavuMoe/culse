#ifndef CULSE_FETCH_H
#define CULSE_FETCH_H

#include "culse/common.h"

/*
 * Hub-only one-shot download of a MaxMind .mmdb from a direct http(s) link the admin typed in.
 * The transfer runs on a detached worker thread; the epoll thread only starts it and polls its
 * status. Nothing is fetched on its own, and the agent binary never links this module.
 */

#define CULSE_FETCH_URL_MAX       512U                  /* including the terminating NUL */
#define CULSE_FETCH_MAX_BYTES     (512ULL * 1024ULL * 1024ULL)
#define CULSE_FETCH_MAX_REDIRECTS 5U
#define CULSE_FETCH_IO_TIMEOUT_MS 20000U                /* connect, and each read or write */
#define CULSE_FETCH_DEADLINE_SEC  1800LL                /* whole transfer, redirects included */

typedef enum {
    CULSE_FETCH_IDLE = 0,
    CULSE_FETCH_RUNNING,
    CULSE_FETCH_DONE,
    CULSE_FETCH_ERROR
} culse_fetch_state_t;

typedef struct {
    culse_fetch_state_t state;
    uint64_t            received; /* body bytes written so far */
    uint64_t            total;    /* Content-Length of the final response, 0 when unknown */
    char                error[48]; /* short snake_case code, empty unless state is ERROR */
} culse_fetch_status_t;

typedef struct culse_fetch culse_fetch_t;

const char *culse_fetch_state_str(culse_fetch_state_t st);

/*
 * CULSE_OK for an http:// or https:// link that fits CULSE_FETCH_URL_MAX, CULSE_ERR_UNSUPPORTED
 * for https:// when this build has no TLS, CULSE_ERR_INVAL for anything else.
 */
culse_err_t culse_fetch_url_check(const char *url);

/*
 * Starts the worker. The body is streamed to "<dest_path>.part", checked for the MaxMind metadata
 * marker, fsynced and renamed onto dest_path; on any failure the .part file is removed and an
 * existing dest_path is left as it was.
 */
culse_err_t culse_fetch_start(const char *url, const char *dest_path, culse_fetch_t **out);

void culse_fetch_status(culse_fetch_t *f, culse_fetch_status_t *out);
const char *culse_fetch_url(const culse_fetch_t *f);
const char *culse_fetch_dest(const culse_fetch_t *f);

/* Drops the caller's reference and asks a running worker to stop. Never blocks. */
void culse_fetch_release(culse_fetch_t *f);

#endif /* CULSE_FETCH_H */
