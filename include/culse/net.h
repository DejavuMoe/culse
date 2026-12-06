#ifndef CULSE_NET_H
#define CULSE_NET_H

#include "culse/common.h"

#include <netinet/in.h>
#include <sys/types.h>

typedef struct culse_conn culse_conn_t;

/* Public unicast address classifiers (shared by Hub and Agent) */
bool culse_ipv4_is_public(const struct in_addr *a);
bool culse_ipv4_str_is_public(const char *ip);
bool culse_ipv6_is_public(const struct in6_addr *a);

/*
 * Open an outbound TCP (use_tls=false) or mbedTLS TLS (use_tls=true) connection.
 * timeout_ms applies to connect and socket read/write timeouts.
 * When use_tls=true, verifies server certificate chain against system CA bundle + SNI.
 */
culse_err_t culse_conn_connect(const char *host, uint16_t port,
                               bool use_tls, uint32_t timeout_ms,
                               culse_conn_t **out_conn);

/* Same as culse_conn_connect, restricted to an address family (AF_UNSPEC / AF_INET / AF_INET6). */
culse_err_t culse_conn_connect_family(const char *host, uint16_t port,
                                      bool use_tls, uint32_t timeout_ms,
                                      int family, culse_conn_t **out_conn);

ssize_t culse_conn_read(culse_conn_t *conn, uint8_t *buf, size_t len);
culse_err_t culse_conn_write_all(culse_conn_t *conn, const uint8_t *buf, size_t len);
size_t culse_conn_pending(const culse_conn_t *conn);
int culse_conn_fd(const culse_conn_t *conn);
void culse_conn_close(culse_conn_t *conn);

#endif /* CULSE_NET_H */
