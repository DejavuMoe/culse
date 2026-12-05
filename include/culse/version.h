#ifndef CULSE_VERSION_H
#define CULSE_VERSION_H

#define CULSE_VERSION          "0.1.1"
#define CULSE_USER_AGENT       "culse/" CULSE_VERSION
#define CULSE_WIRE_VERSION     2U

/* Hard security & resource limits */
#define CULSE_MAX_FRAME_BYTES  65536U
#define CULSE_MAX_JSON_BYTES   65536U
#define CULSE_MAX_JSON_DEPTH   16U
#define CULSE_MAX_PING_TARGETS 8U
#define CULSE_TOKEN_BYTES      32U
#define CULSE_HASH_BYTES       32U

#ifndef CULSE_HAVE_SQLITE3
#define CULSE_HAVE_SQLITE3 0
#endif

#ifndef CULSE_HAVE_MBEDTLS
#define CULSE_HAVE_MBEDTLS 0
#endif

#ifndef CULSE_HAVE_MAXMINDDB
#define CULSE_HAVE_MAXMINDDB 0
#endif

#endif /* CULSE_VERSION_H */
