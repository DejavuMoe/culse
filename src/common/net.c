#include "culse/net.h"
#include "culse/version.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#if CULSE_HAVE_MBEDTLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#endif

typedef enum {
    CONN_TLS_PLAIN = 0,
    CONN_TLS_INIT,
    CONN_TLS_HANDSHAKING,
    CONN_TLS_ESTABLISHED
} conn_tls_state_t;

struct culse_conn {
    int              fd;
    conn_tls_state_t tls_state;
#if CULSE_HAVE_MBEDTLS
    mbedtls_net_context      net;
    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_x509_crt         cacert;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_entropy_context  entropy;
#endif
};

bool culse_ipv4_is_public(const struct in_addr *a) {
    if (a == NULL) return false;
    uint32_t h = ntohl(a->s_addr);
    uint8_t b0 = (uint8_t)(h >> 24U), b1 = (uint8_t)(h >> 16U);
    if (b0 == 0U || b0 == 10U || b0 == 127U || b0 >= 224U) return false;
    if (b0 == 100U && (b1 & 0xC0U) == 64U) return false;   /* CGNAT 100.64/10 */
    if (b0 == 169U && b1 == 254U) return false;
    if (b0 == 172U && (b1 & 0xF0U) == 16U) return false;
    if (b0 == 192U && b1 == 168U) return false;
    if ((h & 0xFFFFFF00U) == 0xC0000200U) return false;    /* 192.0.2/24 documentation */
    return true;
}

bool culse_ipv4_str_is_public(const char *ip) {
    if (ip == NULL || ip[0] == '\0') return false;
    struct in_addr a4;
    if (inet_pton(AF_INET, ip, &a4) != 1) return false;
    return culse_ipv4_is_public(&a4);
}

bool culse_ipv6_is_public(const struct in6_addr *a) {
    if (a == NULL) return false;
    if ((a->s6_addr[0] & 0xE0U) != 0x20U) return false;    /* global unicast 2000::/3 only */
    if (a->s6_addr[0] == 0x20U && a->s6_addr[1] == 0x01U &&
        a->s6_addr[2] == 0x0DU && a->s6_addr[3] == 0xB8U) return false; /* 2001:db8::/32 */
    return true;
}

static void set_socket_timeout(int fd, uint32_t timeout_ms) {
    if (fd < 0 || timeout_ms == 0U) return;
    struct timeval tv;
    tv.tv_sec = (time_t)(timeout_ms / 1000U);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U);
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int tcp_connect_plain(const char *host, uint16_t port, uint32_t timeout_ms, int family) {
    char port_str[16];
    (void)snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        set_socket_timeout(fd, timeout_ms);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    return fd;
}

#if CULSE_HAVE_MBEDTLS
static bool load_system_ca_bundle(mbedtls_x509_crt *cacert) {
    static const char *const ca_paths[] = {
        "/etc/ssl/certs/ca-certificates.crt", /* Debian, Ubuntu, Alpine */
        "/etc/ssl/cert.pem",                  /* Alpine / BSD fallback */
        "/etc/pki/tls/certs/ca-bundle.crt"    /* RHEL / Fedora */
    };
    for (size_t i = 0; i < sizeof(ca_paths) / sizeof(ca_paths[0]); i++) {
        if (access(ca_paths[i], R_OK) == 0 &&
            mbedtls_x509_crt_parse_file(cacert, ca_paths[i]) == 0) {
            return true;
        }
    }
    return false;
}
#endif

culse_err_t culse_conn_connect_family(const char *host, uint16_t port,
                                      bool use_tls, uint32_t timeout_ms,
                                      int family, culse_conn_t **out_conn) {
    if (host == NULL || port == 0U || out_conn == NULL) {
        return CULSE_ERR_INVAL;
    }
    *out_conn = NULL;

#if !CULSE_HAVE_MBEDTLS
    if (use_tls) {
        return CULSE_ERR_UNSUPPORTED;
    }
#endif

    culse_conn_t *c = calloc(1U, sizeof(*c));
    if (c == NULL) return CULSE_ERR_NOMEM;
    c->fd = -1;
    c->tls_state = CONN_TLS_PLAIN;

#if CULSE_HAVE_MBEDTLS
    if (!use_tls) {
#endif
        c->fd = tcp_connect_plain(host, port, timeout_ms, family);
        if (c->fd < 0) {
            free(c);
            return CULSE_ERR_IO;
        }
        *out_conn = c;
        return CULSE_OK;
#if CULSE_HAVE_MBEDTLS
    }
    c->tls_state = CONN_TLS_INIT;
    mbedtls_net_init(&c->net);
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_x509_crt_init(&c->cacert);
    mbedtls_ctr_drbg_init(&c->ctr_drbg);
    mbedtls_entropy_init(&c->entropy);

    const char *pers = CULSE_USER_AGENT;
    if (mbedtls_ctr_drbg_seed(&c->ctr_drbg, mbedtls_entropy_func, &c->entropy,
                              (const unsigned char *)pers, strlen(pers)) != 0) {
        culse_conn_close(c);
        return CULSE_ERR_IO;
    }
    if (!load_system_ca_bundle(&c->cacert)) {
        culse_conn_close(c);
        return CULSE_ERR_IO;
    }

    int fd = tcp_connect_plain(host, port, timeout_ms, family);
    if (fd < 0) {
        culse_conn_close(c);
        return CULSE_ERR_IO;
    }
    c->net.fd = fd;
    c->fd = fd;

    if (mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        culse_conn_close(c);
        return CULSE_ERR_IO;
    }
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->conf, &c->cacert, NULL);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->ctr_drbg);

    if (mbedtls_ssl_setup(&c->ssl, &c->conf) != 0 ||
        mbedtls_ssl_set_hostname(&c->ssl, host) != 0) {
        culse_conn_close(c);
        return CULSE_ERR_IO;
    }
    mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, mbedtls_net_recv, NULL);

    c->tls_state = CONN_TLS_HANDSHAKING;
    int ret;
    while ((ret = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
            culse_conn_close(c);
            return CULSE_ERR_AUTH;
        }
    }
    if (mbedtls_ssl_get_verify_result(&c->ssl) != 0U) {
        culse_conn_close(c);
        return CULSE_ERR_AUTH;
    }

    c->tls_state = CONN_TLS_ESTABLISHED;
    *out_conn = c;
    return CULSE_OK;
#endif
}

culse_err_t culse_conn_connect(const char *host, uint16_t port,
                               bool use_tls, uint32_t timeout_ms,
                               culse_conn_t **out_conn) {
    return culse_conn_connect_family(host, port, use_tls, timeout_ms, AF_UNSPEC, out_conn);
}

ssize_t culse_conn_read(culse_conn_t *conn, uint8_t *buf, size_t len) {
    if (conn == NULL || buf == NULL || len == 0U) return -1;
#if CULSE_HAVE_MBEDTLS
    if (conn->tls_state == CONN_TLS_ESTABLISHED) {
        int r = mbedtls_ssl_read(&conn->ssl, buf, len);
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            errno = EAGAIN;
            return -1;
        }
        if (r < 0) {
            errno = EIO;
            return -1;
        }
        return (ssize_t)r;
    }
#endif
    ssize_t n;
    do {
        n = recv(conn->fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);
    return n;
}

size_t culse_conn_pending(const culse_conn_t *conn) {
    if (conn == NULL) return 0U;
#if CULSE_HAVE_MBEDTLS
    if (conn->tls_state == CONN_TLS_ESTABLISHED) {
        return mbedtls_ssl_get_bytes_avail(&conn->ssl);
    }
#endif
    return 0U;
}

culse_err_t culse_conn_write_all(culse_conn_t *conn, const uint8_t *buf, size_t len) {
    if (conn == NULL || (buf == NULL && len > 0U)) return CULSE_ERR_INVAL;
    size_t off = 0;
    while (off < len) {
#if CULSE_HAVE_MBEDTLS
        if (conn->tls_state == CONN_TLS_ESTABLISHED) {
            int w = mbedtls_ssl_write(&conn->ssl, buf + off, len - off);
            if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (w <= 0) return CULSE_ERR_IO;
            off += (size_t)w;
            continue;
        }
#endif
        ssize_t n = send(conn->fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return CULSE_ERR_IO;
        off += (size_t)n;
    }
    return CULSE_OK;
}

int culse_conn_fd(const culse_conn_t *conn) {
    return conn ? conn->fd : -1;
}

void culse_conn_close(culse_conn_t *conn) {
    if (conn == NULL) return;
#if CULSE_HAVE_MBEDTLS
    if (conn->tls_state != CONN_TLS_PLAIN) {
        if (conn->tls_state == CONN_TLS_ESTABLISHED && conn->net.fd >= 0) {
            (void)mbedtls_ssl_close_notify(&conn->ssl);
        }
        mbedtls_net_free(&conn->net);
        mbedtls_x509_crt_free(&conn->cacert);
        mbedtls_ssl_free(&conn->ssl);
        mbedtls_ssl_config_free(&conn->conf);
        mbedtls_ctr_drbg_free(&conn->ctr_drbg);
        mbedtls_entropy_free(&conn->entropy);
        conn->fd = -1;
        conn->tls_state = CONN_TLS_PLAIN;
    }
#endif
    if (conn->fd >= 0) {
        close(conn->fd);
        conn->fd = -1;
    }
    free(conn);
}
