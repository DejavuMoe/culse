#include "culse/common.h"
#include "culse/crypto.h"
#include "culse/version.h"

#include "yyjson.h"

#if CULSE_HAVE_SQLITE3
#include <sqlite3.h>
#endif

#if CULSE_HAVE_MBEDTLS
#include <mbedtls/version.h>
#endif

#if CULSE_HAVE_MAXMINDDB
#include <maxminddb.h>
#endif

#include <stdio.h>
#include <string.h>

static void print_version(void) {
    printf("culse-hub %s (wire=%u, ua=%s)\n",
           CULSE_VERSION, CULSE_WIRE_VERSION, CULSE_USER_AGENT);
    printf("capabilities: yyjson=%s monocypher=4.0.2", YYJSON_VERSION_STRING);
#if CULSE_HAVE_SQLITE3
    printf(" sqlite3=%s", sqlite3_libversion());
#else
    printf(" sqlite3=disabled");
#endif
#if CULSE_HAVE_MBEDTLS
    char mbed_ver[32];
    mbedtls_version_get_string(mbed_ver);
    printf(" mbedtls=%s", mbed_ver);
#else
    printf(" mbedtls=disabled");
#endif
#if CULSE_HAVE_MAXMINDDB
    printf(" maxminddb=%s", MMDB_lib_version());
#else
    printf(" maxminddb=disabled");
#endif
    putchar('\n');
}

static void print_usage(const char *prog) {
    printf("Usage: %s [OPTIONS]\n"
           "  -c, --config <path>   Path to culse.ini (default: /etc/culse/culse.ini)\n"
           "  -v, --version         Show version and compiled capabilities\n"
           "  -h, --help            Show this help message\n",
           prog ? prog : "culse-hub");
}

int main(int argc, char **argv) {
    const char *config_path = "/etc/culse/culse.ini";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            config_path = argv[++i];
            continue;
        }
        CULSE_LOGE("hub", "unknown option: %s", argv[i]);
        print_usage(argv[0]);
        return 2;
    }

    CULSE_LOGI("hub", "culse-hub %s initialized (config=%s)", CULSE_VERSION, config_path);
    CULSE_LOGI("hub", "M0 skeleton ready; HTTP/WS server and SQLite engine arrive in M1/M3.");
    return 0;
}
