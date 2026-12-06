#ifndef CULSE_HTTP_H
#define CULSE_HTTP_H

#include "culse/common.h"

#define CULSE_HTTP_MAX_HEAD_BYTES 8192U
#define CULSE_HTTP_MAX_HEADERS    32U

typedef struct {
    const char *name;
    size_t      name_len;
    const char *value;
    size_t      value_len;
} culse_http_hdr_t;

typedef enum {
    CULSE_HTTP_OK        =  0,
    CULSE_HTTP_NEED_MORE =  1,
    CULSE_HTTP_ERR       = -1
} culse_http_parse_status_t;

typedef struct {
    char             method[16];
    char             path[256];
    char             query[256];
    size_t           head_len; /* bytes including trailing \r\n\r\n */
    size_t           num_headers;
    culse_http_hdr_t headers[CULSE_HTTP_MAX_HEADERS];
} culse_http_req_t;

typedef struct {
    int              status_code;
    size_t           head_len;
    size_t           num_headers;
    culse_http_hdr_t headers[CULSE_HTTP_MAX_HEADERS];
} culse_http_resp_t;

typedef struct {
    char     scheme[12]; /* http, https, ws, wss */
    char     host[128];
    uint16_t port;
    char     path[256];
    bool     is_tls;
} culse_url_t;

/*
 * Parse HTTP/1.x request head (zero-copy header slices pointing into buf).
 * Returns CULSE_HTTP_OK (0), CULSE_HTTP_NEED_MORE (1), or CULSE_HTTP_ERR (-1).
 */
culse_http_parse_status_t culse_http_parse_request(const char *buf, size_t len, culse_http_req_t *out);

/* Parse HTTP/1.x response head. Returns CULSE_HTTP_OK, CULSE_HTTP_NEED_MORE, or CULSE_HTTP_ERR. */
culse_http_parse_status_t culse_http_parse_response(const char *buf, size_t len, culse_http_resp_t *out);

/* Find offset immediately past "\r\n\r\n" in buf[0..len), or 0 if not present. */
size_t culse_http_find_head_end(const char *buf, size_t len);

/* Case-insensitive ASCII comparison of slice a[0..alen) against NUL-terminated b. */
bool culse_ieq_slice(const char *a, size_t alen, const char *b);

/* Format an HTTP Host header value (brackets IPv6 literals, appends :port for non-default ports). */
bool culse_http_format_host(const char *host, uint16_t port, bool is_tls, char *out, size_t cap);

/* Case-insensitive header lookup */
bool culse_http_header_get(const culse_http_hdr_t *hdrs, size_t count,
                           const char *name, const char **out_val, size_t *out_len);

/* Extract Bearer token from Authorization header */
bool culse_http_bearer_token(const culse_http_hdr_t *hdrs, size_t count,
                             char *out_tok, size_t out_cap);

/* Extract named cookie value from Cookie header */
bool culse_http_cookie_get(const culse_http_hdr_t *hdrs, size_t count,
                           const char *cookie_name, char *out_val, size_t out_cap);

/* Parse ws://, wss://, http://, https:// URL into host/port/path */
culse_err_t culse_url_parse(const char *url, culse_url_t *out);

#endif /* CULSE_HTTP_H */
