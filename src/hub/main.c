#include "culse/common.h"
#include "culse/hub.h"
#include "culse/version.h"

#include "yyjson.h"

#if CULSE_HAVE_SQLITE3
#include <sqlite3.h>
#endif

#if CULSE_HAVE_MBEDTLS
#include <mbedtls/build_info.h>
#if !defined(MBEDTLS_VERSION_MAJOR) || MBEDTLS_VERSION_MAJOR < 4
#error "culse requires mbedTLS >= 4.0 (PSA)"
#endif
#include <mbedtls/version.h>
#endif

#if CULSE_HAVE_MAXMINDDB
#include <maxminddb.h>
#endif

#include <signal.h>
#include <stdio.h>
#include <string.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void print_version(void) {
    printf("culse-hub %s (wire=%u, ua=%s)\n",
           CULSE_VERSION, CULSE_WIRE_VERSION, CULSE_USER_AGENT);
    printf("capabilities: yyjson=%s monocypher=4.0.3", YYJSON_VERSION_STRING);
#if CULSE_HAVE_SQLITE3
    printf(" sqlite3=%s", sqlite3_libversion());
#else
    printf(" sqlite3=disabled");
#endif
#if CULSE_HAVE_MBEDTLS
    printf(" mbedtls=%s", mbedtls_version_get_string());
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

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    culse_hub_t *hub = NULL;
    if (culse_hub_create(config_path, &hub) != CULSE_OK) {
        return 1;
    }
    if (culse_hub_listen(hub, NULL, 0U) != CULSE_OK) {
        CULSE_LOGE("hub", "failed to bind listen socket");
        culse_hub_destroy(hub);
        return 1;
    }

    culse_hub_run(hub, &g_stop);
    CULSE_LOGI("hub", "shutting down cleanly");
    culse_hub_destroy(hub);
    return 0;
}
