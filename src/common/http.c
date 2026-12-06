#include "culse/http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool culse_ieq_slice(const char *a, size_t alen, const char *b) {
    if (a == NULL || b == NULL) return false;
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

size_t culse_http_find_head_end(const char *buf, size_t len) {
    if (buf == NULL || len < 4U) return 0U;
    for (size_t i = 0; i + 3U < len; i++) {
        if (buf[i] == '\r' && buf[i + 1U] == '\n' &&
            buf[i + 2U] == '\r' && buf[i + 3U] == '\n') {
            return i + 4U;
        }
    }
    return 0U;
}

bool culse_http_format_host(const char *host, uint16_t port, bool is_tls, char *out, size_t cap) {
    if (host == NULL || host[0] == '\0' || out == NULL || cap == 0U) return false;
    bool is_default_port = (is_tls && port == 443U) || (!is_tls && port == 80U);
    bool is_v6 = (strchr(host, ':') != NULL);
    int n;
    if (is_default_port) {
        n = is_v6 ? snprintf(out, cap, "[%s]", host) : snprintf(out, cap, "%s", host);
    } else {
        n = is_v6 ? snprintf(out, cap, "[%s]:%u", host, (unsigned)port)
                  : snprintf(out, cap, "%s:%u", host, (unsigned)port);
    }
    if (n <= 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static int parse_headers(const char *p, const char *end,
                         culse_http_hdr_t *hdrs, size_t *out_count) {
    size_t count = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (eol == NULL || eol == p || eol[-1] != '\r') {
            return -1;
        }
        const char *line_end = eol - 1;
        if (line_end == p) {
            break; /* empty line terminates headers */
        }
        if (count >= CULSE_HTTP_MAX_HEADERS) {
            return -1;
        }
        const char *colon = memchr(p, ':', (size_t)(line_end - p));
        if (colon == NULL || colon == p) {
            return -1;
        }
        /* Reject whitespace inside header name */
        for (const char *c = p; c < colon; c++) {
            if (*c <= ' ' || *c >= 0x7f) return -1;
        }
        const char *val = colon + 1;
        while (val < line_end && (*val == ' ' || *val == '\t')) val++;
        const char *vend = line_end;
        while (vend > val && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;

        hdrs[count].name = p;
        hdrs[count].name_len = (size_t)(colon - p);
        hdrs[count].value = val;
        hdrs[count].value_len = (size_t)(vend - val);
        count++;
        p = eol + 1;
    }
    *out_count = count;
    return 0;
}

culse_http_parse_status_t culse_http_parse_request(const char *buf, size_t len, culse_http_req_t *out) {
    if (buf == NULL || out == NULL) return CULSE_HTTP_ERR;
    memset(out, 0, sizeof(*out));

    size_t scan_len = len > CULSE_HTTP_MAX_HEAD_BYTES ? CULSE_HTTP_MAX_HEAD_BYTES : len;
    size_t head_len = culse_http_find_head_end(buf, scan_len);
    if (head_len == 0U) {
        return (len >= CULSE_HTTP_MAX_HEAD_BYTES) ? CULSE_HTTP_ERR : CULSE_HTTP_NEED_MORE;
    }
    const char *head_end = buf + head_len;
    out->head_len = head_len;

    const char *eol = memchr(buf, '\n', out->head_len);
    if (eol == NULL || eol == buf || eol[-1] != '\r') return CULSE_HTTP_ERR;
    const char *line_end = eol - 1;

    const char *sp1 = memchr(buf, ' ', (size_t)(line_end - buf));
    if (sp1 == NULL || sp1 == buf) return CULSE_HTTP_ERR;
    size_t mlen = (size_t)(sp1 - buf);
    if (mlen >= sizeof(out->method)) return CULSE_HTTP_ERR;
    memcpy(out->method, buf, mlen);
    out->method[mlen] = '\0';

    const char *target = sp1 + 1;
    const char *sp2 = memchr(target, ' ', (size_t)(line_end - target));
    if (sp2 == NULL || sp2 == target) return CULSE_HTTP_ERR;
    size_t tlen = (size_t)(sp2 - target);

    const char *qmark = memchr(target, '?', tlen);
    size_t plen = qmark ? (size_t)(qmark - target) : tlen;
    if (plen == 0U || plen >= sizeof(out->path) || target[0] != '/') return CULSE_HTTP_ERR;
    memcpy(out->path, target, plen);
    out->path[plen] = '\0';

    if (qmark != NULL) {
        size_t qlen = (size_t)(sp2 - (qmark + 1));
        if (qlen >= sizeof(out->query)) return CULSE_HTTP_ERR;
        memcpy(out->query, qmark + 1, qlen);
        out->query[qlen] = '\0';
    }

    const char *ver = sp2 + 1;
    size_t vlen = (size_t)(line_end - ver);
    if (vlen != 8U || memcmp(ver, "HTTP/1.", 7U) != 0 ||
        (ver[7] != '0' && ver[7] != '1')) {
        return CULSE_HTTP_ERR;
    }

    if (parse_headers(eol + 1, head_end, out->headers, &out->num_headers) != 0) {
        return CULSE_HTTP_ERR;
    }
    return CULSE_HTTP_OK;
}

culse_http_parse_status_t culse_http_parse_response(const char *buf, size_t len, culse_http_resp_t *out) {
    if (buf == NULL || out == NULL) return CULSE_HTTP_ERR;
    memset(out, 0, sizeof(*out));

    size_t scan_len = len > CULSE_HTTP_MAX_HEAD_BYTES ? CULSE_HTTP_MAX_HEAD_BYTES : len;
    size_t head_len = culse_http_find_head_end(buf, scan_len);
    if (head_len == 0U) {
        return (len >= CULSE_HTTP_MAX_HEAD_BYTES) ? CULSE_HTTP_ERR : CULSE_HTTP_NEED_MORE;
    }
    const char *head_end = buf + head_len;
    out->head_len = head_len;

    const char *eol = memchr(buf, '\n', out->head_len);
    if (eol == NULL || eol == buf || eol[-1] != '\r') return CULSE_HTTP_ERR;
    const char *line_end = eol - 1;
    if ((size_t)(line_end - buf) < 12U || memcmp(buf, "HTTP/1.", 7U) != 0 ||
        (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ') {
        return CULSE_HTTP_ERR;
    }
    if (!isdigit((unsigned char)buf[9]) || !isdigit((unsigned char)buf[10]) ||
        !isdigit((unsigned char)buf[11])) {
        return CULSE_HTTP_ERR;
    }
    out->status_code = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');

    if (parse_headers(eol + 1, head_end, out->headers, &out->num_headers) != 0) {
        return CULSE_HTTP_ERR;
    }
    return CULSE_HTTP_OK;
}

bool culse_http_header_get(const culse_http_hdr_t *hdrs, size_t count,
                           const char *name, const char **out_val, size_t *out_len) {
    if (hdrs == NULL || name == NULL) return false;
    for (size_t i = 0; i < count; i++) {
        if (culse_ieq_slice(hdrs[i].name, hdrs[i].name_len, name)) {
            if (out_val) *out_val = hdrs[i].value;
            if (out_len) *out_len = hdrs[i].value_len;
            return true;
        }
    }
    return false;
}

bool culse_http_bearer_token(const culse_http_hdr_t *hdrs, size_t count,
                             char *out_tok, size_t out_cap) {
    const char *val = NULL;
    size_t vlen = 0;
    if (!culse_http_header_get(hdrs, count, "Authorization", &val, &vlen)) {
        return false;
    }
    if (vlen <= 7U || !culse_ieq_slice(val, 6U, "Bearer") || val[6] != ' ') {
        return false;
    }
    const char *tok = val + 7U;
    size_t tlen = vlen - 7U;
    while (tlen > 0U && *tok == ' ') { tok++; tlen--; }
    if (tlen == 0U || tlen >= out_cap) return false;
    memcpy(out_tok, tok, tlen);
    out_tok[tlen] = '\0';
    return true;
}

bool culse_http_cookie_get(const culse_http_hdr_t *hdrs, size_t count,
                           const char *cookie_name, char *out_val, size_t out_cap) {
    const char *val = NULL;
    size_t vlen = 0;
    if (cookie_name == NULL || out_val == NULL || out_cap == 0U) return false;
    if (!culse_http_header_get(hdrs, count, "Cookie", &val, &vlen)) return false;

    size_t nlen = strlen(cookie_name);
    const char *p = val;
    const char *end = val + vlen;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == ';')) p++;
        const char *semi = memchr(p, ';', (size_t)(end - p));
        const char *pair_end = semi ? semi : end;
        const char *eq = memchr(p, '=', (size_t)(pair_end - p));
        if (eq != NULL && (size_t)(eq - p) == nlen && memcmp(p, cookie_name, nlen) == 0) {
            const char *v = eq + 1;
            size_t vl = (size_t)(pair_end - v);
            while (vl > 0U && v[vl - 1] == ' ') vl--;
            if (vl >= out_cap) return false;
            memcpy(out_val, v, vl);
            out_val[vl] = '\0';
            return true;
        }
        p = semi ? (semi + 1) : end;
    }
    return false;
}

culse_err_t culse_url_parse(const char *url, culse_url_t *out) {
    if (url == NULL || out == NULL) return CULSE_ERR_INVAL;
    memset(out, 0, sizeof(*out));

    const char *sep = strstr(url, "://");
    if (sep == NULL) return CULSE_ERR_INVAL;
    size_t slen = (size_t)(sep - url);
    if (slen == 0U || slen >= sizeof(out->scheme)) return CULSE_ERR_INVAL;
    for (size_t i = 0; i < slen; i++) {
        out->scheme[i] = (char)tolower((unsigned char)url[i]);
    }
    out->scheme[slen] = '\0';

    uint16_t default_port = 0;
    if (strcmp(out->scheme, "http") == 0 || strcmp(out->scheme, "ws") == 0) {
        default_port = 80;
        out->is_tls = false;
    } else if (strcmp(out->scheme, "https") == 0 || strcmp(out->scheme, "wss") == 0) {
        default_port = 443;
        out->is_tls = true;
    } else {
        return CULSE_ERR_INVAL;
    }

    const char *p = sep + 3;
    const char *host_start = p;
    const char *host_end = NULL;
    const char *port_start = NULL;

    if (*p == '[') {
        /* IPv6 literal */
        host_start = p + 1;
        host_end = strchr(host_start, ']');
        if (host_end == NULL) return CULSE_ERR_INVAL;
        p = host_end + 1;
        if (*p == ':') {
            port_start = p + 1;
        }
    } else {
        while (*p != '\0' && *p != ':' && *p != '/' && *p != '?') p++;
        host_end = p;
        if (*p == ':') {
            port_start = p + 1;
        }
    }

    size_t hlen = (size_t)(host_end - host_start);
    if (hlen == 0U || hlen >= sizeof(out->host)) return CULSE_ERR_INVAL;
    memcpy(out->host, host_start, hlen);
    out->host[hlen] = '\0';

    if (port_start != NULL) {
        char *endptr = NULL;
        unsigned long pv = strtoul(port_start, &endptr, 10);
        if (endptr == port_start || pv == 0UL || pv > 65535UL) return CULSE_ERR_INVAL;
        out->port = (uint16_t)pv;
        p = endptr;
    } else {
        out->port = default_port;
    }

    if (*p == '\0') {
        out->path[0] = '/';
        out->path[1] = '\0';
    } else if (*p == '/') {
        size_t plen = strlen(p);
        if (plen >= sizeof(out->path)) return CULSE_ERR_LIMIT;
        memcpy(out->path, p, plen + 1U);
    } else {
        return CULSE_ERR_INVAL;
    }
    return CULSE_OK;
}
