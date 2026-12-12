/*
 * The hub's HTTP routes: a table matched in order, the request helpers the routes share, and the
 * public routes. Back-office routes live in http_admin.c, WebSocket sessions in server.c.
 */
#include "hub_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* ---- Request helpers ---- */

static bool parse_ip_slice(const char *p, size_t len, char *out, size_t cap) {
    while (len > 0U && (*p == ' ' || *p == '\t')) { p++; len--; }
    while (len > 0U && (p[len - 1U] == ' ' || p[len - 1U] == '\t')) len--;
    if (len == 0U || len >= cap || len >= 64U) return false;
    char tmp[64];
    memcpy(tmp, p, len);
    tmp[len] = '\0';
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, tmp, &a4) == 1) {
        return inet_ntop(AF_INET, &a4, out, (socklen_t)cap) != NULL;
    }
    if (inet_pton(AF_INET6, tmp, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(&a4, &a6.s6_addr[12], sizeof(a4));
            return inet_ntop(AF_INET, &a4, out, (socklen_t)cap) != NULL;
        }
        return inet_ntop(AF_INET6, &a6, out, (socklen_t)cap) != NULL;
    }
    return false;
}

/*
 * Resolve real client IP when sitting behind a local reverse proxy (loopback socket peer only).
 * The login rate limit is keyed by this, so a client must not be able to choose it. The last entry
 * of X-Forwarded-For is the one the local proxy appended (nginx $proxy_add_x_forwarded_for) or
 * wrote (Caddy); everything before it, and X-Real-IP from a proxy that does not set it, is whatever
 * the client sent. X-Real-IP is used only when there is no X-Forwarded-For at all.
 */
void hub_req_client_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap) {
    culse_strlcpy(out, cap, c->peer_ip);
    if (!hub_peer_is_loopback(c->peer_ip)) return;

    const char *v = NULL;
    size_t vl = 0;
    /* A proxy that adds its own header line instead of extending the client's: the last line counts */
    for (size_t i = 0; i < req->num_headers; i++) {
        const culse_http_hdr_t *h = &req->headers[i];
        if (culse_ieq_slice(h->name, h->name_len, "X-Forwarded-For")) {
            v = h->value;
            vl = h->value_len;
        }
    }
    if (v != NULL) {
        const char *end = v + vl;
        while (end > v && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == ',')) end--;
        const char *start = end;
        while (start > v && start[-1] != ',') start--;
        (void)parse_ip_slice(start, (size_t)(end - start), out, cap);
        return;
    }
    if (culse_http_header_get(req->headers, req->num_headers, "X-Real-IP", &v, &vl)) {
        (void)parse_ip_slice(v, vl, out, cap);
    }
}

/*
 * Same as hub_req_client_ip, for Bearer-authenticated agent endpoints (/ws/agent and /api/agent/ip):
 * also checks CF-Connecting-IP when behind a loopback proxy so agents behind Cloudflare report
 * their true egress IP even when the local proxy did not rewrite X-Real-IP from Cloudflare ranges.
 */
void hub_req_agent_ip(const hub_conn_t *c, const culse_http_req_t *req, char *out, size_t cap) {
    if (hub_peer_is_loopback(c->peer_ip)) {
        const char *v = NULL;
        size_t vl = 0;
        if (culse_http_header_get(req->headers, req->num_headers, "CF-Connecting-IP", &v, &vl) &&
            parse_ip_slice(v, vl, out, cap)) {
            return;
        }
    }
    hub_req_client_ip(c, req, out, cap);
}

static bool req_is_https(const hub_conn_t *c, const culse_http_req_t *req) {
    if (!hub_peer_is_loopback(c->peer_ip)) return false;
    const char *v = NULL;
    size_t vl = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "X-Forwarded-Proto", &v, &vl)) {
        return false;
    }
    return vl == 5U &&
           tolower((unsigned char)v[0]) == 'h' && tolower((unsigned char)v[1]) == 't' &&
           tolower((unsigned char)v[2]) == 't' && tolower((unsigned char)v[3]) == 'p' &&
           tolower((unsigned char)v[4]) == 's';
}

/* Splits "host[:port]" / "[v6]:port"; port 0 when none is given. False for a malformed authority. */
static bool split_authority(const char *a, size_t len, const char **host, size_t *host_len, uint32_t *port) {
    *port = 0U;
    size_t hl = len;
    if (len > 0U && a[0] == '[') {
        const char *rb = memchr(a, ']', len);
        if (rb == NULL) return false;
        hl = (size_t)(rb - a) + 1U;
    } else {
        const char *colon = NULL;
        for (size_t i = 0; i < len; i++) {
            if (a[i] == ':') colon = a + i;
        }
        if (colon != NULL) hl = (size_t)(colon - a);
    }
    if (hl == 0U) return false;
    if (hl < len) {
        if (a[hl] != ':' || hl + 1U == len || len - hl - 1U > 5U) return false;
        uint32_t p = 0U;
        for (size_t i = hl + 1U; i < len; i++) {
            if (!isdigit((unsigned char)a[i])) return false;
            p = p * 10U + (uint32_t)(a[i] - '0');
        }
        if (p == 0U || p > 65535U) return false;
        *port = p;
    }
    *host = a;
    *host_len = hl;
    return true;
}

/*
 * A browser names the page that sent a request in Origin. A state-changing request or a live
 * socket opened by a page from another site is refused: Origin must name the host this request was
 * sent to. When Host carries no port (a proxy that forwards only the name, like nginx's $host),
 * only the names are compared; otherwise the ports must match too, Origin's default port counting
 * when it names none. No Origin at all is not a browser page (curl, scripts): allowed.
 */
static bool req_origin_ok(const culse_http_req_t *req) {
    const char *o = NULL, *h = NULL;
    size_t ol = 0, hl = 0;
    if (!culse_http_header_get(req->headers, req->num_headers, "Origin", &o, &ol)) return true;
    if (!culse_http_header_get(req->headers, req->num_headers, "Host", &h, &hl)) return false;
    while (ol > 0U && (o[ol - 1U] == ' ' || o[ol - 1U] == '\t')) ol--;
    while (hl > 0U && (h[hl - 1U] == ' ' || h[hl - 1U] == '\t')) hl--;

    uint32_t def_port;
    size_t skip;
    if (ol > 7U && culse_ieq_slice(o, 7U, "http://")) {
        def_port = 80U; skip = 7U;
    } else if (ol > 8U && culse_ieq_slice(o, 8U, "https://")) {
        def_port = 443U; skip = 8U;
    } else {
        return false; /* "null", or a scheme no page of ours is served from */
    }
    const char *oh, *hh;
    size_t ohl, hhl;
    uint32_t op, hp;
    if (!split_authority(o + skip, ol - skip, &oh, &ohl, &op) ||
        !split_authority(h, hl, &hh, &hhl, &hp)) {
        return false;
    }
    if (ohl != hhl) return false;
    for (size_t i = 0; i < ohl; i++) {
        if (tolower((unsigned char)oh[i]) != tolower((unsigned char)hh[i])) return false;
    }
    if (hp == 0U) return true;
    return (op != 0U ? op : def_port) == hp;
}

static bool extract_query_param(const char *query, const char *key, char *out, size_t cap) {
    if (query == NULL || key == NULL || out == NULL || cap == 0U) return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t slen = amp ? (size_t)(amp - p) : strlen(p);
        if (slen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = slen - klen - 1U;
            if (vlen >= cap) vlen = cap - 1U;
            memcpy(out, p + klen + 1U, vlen);
            out[vlen] = '\0';
            return true;
        }
        p = amp ? (amp + 1) : (p + slen);
    }
    return false;
}

bool hub_req_is_admin(culse_hub_t *hub, const culse_http_req_t *req) {
    char sid[CULSE_SID_HEX_LEN + 8U];
    if (!culse_http_cookie_get(req->headers, req->num_headers, "culse_sid", sid, sizeof(sid))) {
        return false;
    }
    return culse_auth_verify_session(&hub->auth, sid);
}

/*
 * Enforces the contract JSON payload size (CULSE_MAX_JSON_BYTES) and maximum nesting depth
 * (CULSE_MAX_JSON_DEPTH = 16) before invoking yyjson_read().
 */
static bool json_depth_within_limit(const char *body, size_t len, unsigned max_depth) {
    unsigned depth = 0U;
    bool in_str = false;
    bool esc = false;
    for (size_t i = 0; i < len; i++) {
        char ch = body[i];
        if (in_str) {
            if (esc) { esc = false; continue; }
            if (ch == '\\') { esc = true; continue; }
            if (ch == '"') in_str = false;
            continue;
        }
        if (ch == '"') {
            in_str = true;
        } else if (ch == '{' || ch == '[') {
            if (++depth > max_depth) return false;
        } else if (ch == '}' || ch == ']') {
            if (depth > 0U) depth--;
        }
    }
    return true;
}

yyjson_doc *hub_read_json(const char *body, size_t body_len) {
    if (body == NULL || body_len == 0U || body_len > CULSE_MAX_JSON_BYTES) return NULL;
    if (!json_depth_within_limit(body, body_len, CULSE_MAX_JSON_DEPTH)) return NULL;
    /* JSON text is UTF-8; checked here as well so no flag of the parser can let a broken string in */
    if (!culse_utf8_valid(body, body_len)) return NULL;
    return yyjson_read(body, body_len, 0);
}

/*
 * Argon2 runs on the event loop, so at most one verification runs per loop tick: a request that
 * would run a second keeps its bytes, is marked deferred, and is taken up again on the next tick
 * (with no wait in epoll), after the events that came in meanwhile. auth.c caps the total time.
 */
bool hub_kdf_defer(culse_hub_t *hub, hub_conn_t *c) {
    if (hub->kdf_used_tick != hub->loop_tick) return false;
    c->deferred = true;
    return true;
}

void hub_kdf_note(culse_hub_t *hub, uint64_t runs_before) {
    if (hub->auth.kdf_runs != runs_before) hub->kdf_used_tick = hub->loop_tick;
}

/* ---- Public routes ---- */

/* Authenticated agent egress-IP echo (used by NAT IPv4 agents over forced AF_INET) */
static void route_agent_ip(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    char bearer[160];
    char node_id[32];
    bool ok = culse_http_bearer_token(req->headers, req->num_headers, bearer, sizeof(bearer)) &&
              culse_auth_verify_node_token(&hub->auth, bearer, node_id, sizeof(node_id));
    culse_wipe(bearer, sizeof(bearer));
    if (!ok) {
        hub_send_json(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_token\"}");
        return;
    }
    char client_ip[64];
    hub_req_agent_ip(c, req, client_ip, sizeof(client_ip));
    char out[96];
    (void)snprintf(out, sizeof(out), "{\"ip\":\"%s\"}", client_ip);
    hub_send_json(hub, c, 200, "OK", "Cache-Control: no-store\r\n", out);
}

/* Public and role-projected state */
static void route_state(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    bool is_admin = x->is_admin;
    char *json = culse_proj_state_json_ex(hub, is_admin, true);
    if (json == NULL) {
        hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
        return;
    }
    hub_send_json(hub, c, 200, "OK", "Cache-Control: no-store\r\n", json);
    free(json);
}

/* GET /api/nodes/<id>/history */
static void route_history(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    bool is_admin = x->is_admin;
    const char *rest = req->path + 11U;
    const char *slash = strchr(rest, '/');
    size_t idlen = (size_t)(slash - rest);
    if (idlen == 0U || idlen >= 32U) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_node_id\"}");
        return;
    }
    char node_id[32];
    memcpy(node_id, rest, idlen);
    node_id[idlen] = '\0';

    char range[16] = "24h";
    (void)extract_query_param(req->query, "range", range, sizeof(range));

    /* Who may see the node is decided for every request; the answer itself may come from the cache */
    culse_err_t err = culse_proj_history_check(hub, node_id, range, is_admin);
    uint64_t now_ms = culse_now_mono_ms();
    const char *cached = (err == CULSE_OK) ? hub_hist_cache_get(hub, node_id, range, now_ms) : NULL;
    if (cached != NULL) {
        hub_send_json(hub, c, 200, "OK", "Cache-Control: no-store\r\n", cached);
        return;
    }
    char *json = (err == CULSE_OK) ? culse_proj_history_json(hub, node_id, range, is_admin, &err) : NULL;
    if (json == NULL) {
        if (err == CULSE_ERR_INVAL) {
            hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_range\"}");
        } else if (err == CULSE_ERR_AUTH) {
            hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
        } else {
            hub_send_json(hub, c, 500, "Internal Server Error", NULL, "{\"error\":\"oom\"}");
        }
        return;
    }
    hub_send_json(hub, c, 200, "OK", "Cache-Control: no-store\r\n", json);
    hub_hist_cache_put(hub, node_id, range, json, now_ms);
}

static void route_login(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    const char *body = x->body;
    size_t body_len = x->body_len;
    if (hub_kdf_defer(hub, c)) return;
    yyjson_doc *doc = hub_read_json(body, body_len);
    if (doc == NULL) {
        hub_send_json(hub, c, 400, "Bad Request", NULL, "{\"error\":\"bad_json\"}");
        return;
    }
    yyjson_val *lroot = yyjson_doc_get_root(doc);
    const char *user_str = yyjson_get_str(yyjson_obj_get(lroot, "username"));
    const char *pw_str = yyjson_get_str(yyjson_obj_get(lroot, "password"));
    char sid[CULSE_SID_HEX_LEN + 1U];
    char client_ip[64];
    hub_req_client_ip(c, req, client_ip, sizeof(client_ip));
    /* A missing field is one more wrong credential: same answer, same rate limit */
    uint64_t kdf_runs = hub->auth.kdf_runs;
    culse_err_t err = culse_auth_login(&hub->auth, client_ip, user_str ? user_str : "",
                                       pw_str ? pw_str : "", sid);
    hub_kdf_note(hub, kdf_runs);
    yyjson_doc_free(doc);

    if (err == CULSE_ERR_LIMIT) {
        hub_send_json(hub, c, 429, "Too Many Requests", NULL, "{\"error\":\"rate_limited\"}");
        return;
    }
    if (err != CULSE_OK) {
        hub_send_json(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"invalid_credentials\"}");
        return;
    }
    char cookie_hdr[224];
    const char *sec = req_is_https(c, req) ? "; Secure" : "";
    (void)snprintf(cookie_hdr, sizeof(cookie_hdr),
                   "Set-Cookie: culse_sid=%s; HttpOnly; SameSite=Strict%s; Path=/; Max-Age=86400\r\n",
                   sid, sec);
    culse_wipe(sid, sizeof(sid));
    hub_send_json(hub, c, 200, "OK", cookie_hdr, "{\"ok\":true}");
}

static void route_logout(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    const culse_http_req_t *req = x->req;
    char sid[CULSE_SID_HEX_LEN + 8U];
    if (culse_http_cookie_get(req->headers, req->num_headers, "culse_sid", sid, sizeof(sid))) {
        culse_auth_logout(&hub->auth, sid);
    }
    char cookie_hdr[160];
    const char *sec = req_is_https(c, req) ? "; Secure" : "";
    (void)snprintf(cookie_hdr, sizeof(cookie_hdr),
                   "Set-Cookie: culse_sid=; HttpOnly; SameSite=Strict%s; Path=/; Max-Age=0\r\n",
                   sec);
    hub_send_json(hub, c, 200, "OK", cookie_hdr, "{\"ok\":true}");
}

/* Upgrades to WebSocket: the session code lives in server.c */
static void route_ws_agent(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    hub_ws_upgrade_agent(hub, c, x->req);
}

static void route_ws_live(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x) {
    hub_ws_upgrade_live(hub, c, x->req);
}

typedef enum {
    MATCH_EXACT,       /* the path is `path` */
    MATCH_PREFIX,      /* the path starts with `path` */
    MATCH_ID_SUFFIX,   /* `path` + something + `suffix` (the middle may hold '/') */
    MATCH_SEGMENT      /* `path` + a segment without '/' (may be empty) + `suffix` */
} route_match_t;

typedef enum {
    ACCESS_ANY,   /* answered before the session cookie is looked at */
    ACCESS_ROLE,  /* gets is_admin */
    ACCESS_ADMIN  /* admins only: 401 auth_required for everyone else */
} route_access_t;

typedef void (*route_fn_t)(culse_hub_t *hub, hub_conn_t *c, const hub_http_ctx_t *x);

typedef struct {
    const char    *method;
    const char    *path;
    const char    *suffix;
    route_match_t  match;
    route_access_t access;
    route_fn_t     fn;
} route_t;

/* Tried in order; the ACCESS_ANY routes come first */
static const route_t k_routes[] = {
    { "GET",    "/ws/agent",                 NULL,        MATCH_EXACT,     ACCESS_ANY,   route_ws_agent },
    { "GET",    "/ws/live",                  NULL,        MATCH_EXACT,     ACCESS_ANY,   route_ws_live },
    { "GET",    "/api/agent/ip",             NULL,        MATCH_EXACT,     ACCESS_ANY,   route_agent_ip },
    { "GET",    "/api/state",                NULL,        MATCH_EXACT,     ACCESS_ROLE,  route_state },
    { "GET",    "/api/nodes/",               "/history",  MATCH_SEGMENT,   ACCESS_ROLE,  route_history },
    { "POST",   "/api/login",                NULL,        MATCH_EXACT,     ACCESS_ROLE,  route_login },
    { "POST",   "/api/logout",               NULL,        MATCH_EXACT,     ACCESS_ROLE,  route_logout },
    { "POST",   "/api/admin/nodes",          NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_node_save },
    { "POST",   "/api/admin/nodes/",         "/traffic",  MATCH_ID_SUFFIX, ACCESS_ADMIN, hub_admin_node_traffic },
    { "POST",   "/api/admin/nodes/",         "/token",    MATCH_ID_SUFFIX, ACCESS_ADMIN, hub_admin_node_token },
    { "DELETE", "/api/admin/nodes/",         NULL,        MATCH_PREFIX,    ACCESS_ADMIN, hub_admin_node_delete },
    { "POST",   "/api/admin/settings",       NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_settings },
    { "POST",   "/api/admin/geoip/download", NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_geoip_download },
    { "POST",   "/api/admin/pings",          NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_pings },
    { "POST",   "/api/admin/alerts/test",    NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_alert_test },
    { "GET",    "/api/admin/backup",         NULL,        MATCH_EXACT,     ACCESS_ADMIN, hub_admin_backup },
};

static bool route_matches(const route_t *r, const culse_http_req_t *req) {
    if (strcmp(req->method, r->method) != 0) return false;
    const char *path = req->path;
    size_t plen = strlen(r->path);
    switch (r->match) {
    case MATCH_EXACT:
        return strcmp(path, r->path) == 0;
    case MATCH_PREFIX:
        return strncmp(path, r->path, plen) == 0;
    case MATCH_ID_SUFFIX: {
        size_t len = strlen(path), slen = strlen(r->suffix);
        return strncmp(path, r->path, plen) == 0 && len > plen + slen &&
               strcmp(path + len - slen, r->suffix) == 0;
    }
    case MATCH_SEGMENT: {
        const char *slash = (strncmp(path, r->path, plen) == 0) ? strchr(path + plen, '/') : NULL;
        return slash != NULL && strcmp(slash, r->suffix) == 0;
    }
    }
    return false;
}

/* Embedded web assets for any other GET (client-side routes fall back to "/"), else 404 */
static void route_static(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req) {
    if (strcmp(req->method, "GET") == 0) {
        const culse_asset_t *asset = culse_asset_find(req->path);
        if (asset == NULL && strncmp(req->path, "/api/", 5U) != 0) {
            asset = culse_asset_find("/");
        }
        if (asset != NULL) {
            bool hashed = (strncmp(asset->path, "/assets/", 8U) == 0);
            const char *extra = asset->gzipped
                ? (hashed
                    ? "Content-Encoding: gzip\r\nCache-Control: public, max-age=31536000, immutable\r\n"
                    : "Content-Encoding: gzip\r\nCache-Control: no-cache\r\n")
                : "Cache-Control: no-cache\r\n";
            hub_send_http(hub, c, 200, "OK", asset->content_type, extra, asset->data, asset->len);
            return;
        }
    }
    hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
}

void hub_http_dispatch(culse_hub_t *hub, hub_conn_t *c, const culse_http_req_t *req,
                       const char *body, size_t body_len) {
    bool is_get = strcmp(req->method, "GET") == 0;
    /* A connection that took one of the slots kept for agents may only become an agent */
    if (c->reserved && !(is_get && strcmp(req->path, "/ws/agent") == 0)) {
        hub_send_json(hub, c, 503, "Service Unavailable", NULL, "{\"error\":\"busy\"}");
        return;
    }
    /* Cross-site guard: agents (/ws/agent) are not browsers and are not asked */
    if (((!is_get && strncmp(req->path, "/api/", 5U) == 0) ||
         (is_get && strcmp(req->path, "/ws/live") == 0)) && !req_origin_ok(req)) {
        hub_send_json(hub, c, 403, "Forbidden", NULL, "{\"error\":\"bad_origin\"}");
        return;
    }

    hub_http_ctx_t x = { .req = req, .body = body, .body_len = body_len, .is_admin = false };
    bool role_known = false;
    for (size_t i = 0; i < sizeof(k_routes) / sizeof(k_routes[0]); i++) {
        const route_t *r = &k_routes[i];
        if (r->access != ACCESS_ANY && !role_known) {
            x.is_admin = hub_req_is_admin(hub, req);
            role_known = true;
        }
        if (!route_matches(r, req)) continue;
        if (r->access == ACCESS_ADMIN && !x.is_admin) {
            hub_send_json(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"auth_required\"}");
            return;
        }
        r->fn(hub, c, &x);
        return;
    }
    /* Anything else under /api/admin/ is for admins too, and does not exist for them either */
    if (strncmp(req->path, "/api/admin/", 11U) == 0) {
        if (!x.is_admin) {
            hub_send_json(hub, c, 401, "Unauthorized", NULL, "{\"error\":\"auth_required\"}");
        } else {
            hub_send_json(hub, c, 404, "Not Found", NULL, "{\"error\":\"not_found\"}");
        }
        return;
    }
    route_static(hub, c, req);
}
