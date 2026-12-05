#include "culse/common.h"
#include "culse/version.h"

#if CULSE_HAVE_MBEDTLS
#include <mbedtls/version.h>
#endif

#include <stdio.h>
#include <string.h>

static void print_version(void) {
    printf("culse-agent %s (wire=%u, ua=%s, control_plane=none)\n",
           CULSE_VERSION, CULSE_WIRE_VERSION, CULSE_USER_AGENT);
#if CULSE_HAVE_MBEDTLS
    char mbed_ver[32];
    mbedtls_version_get_string(mbed_ver);
    printf("tls: mbedtls=%s\n", mbed_ver);
#else
    printf("tls: mbedtls=disabled\n");
#endif
}

static void print_usage(const char *prog) {
    printf("Usage: %s [OPTIONS]\n"
           "  --hub <ws://|wss://url>   Hub WebSocket endpoint\n"
           "  --token-file <path>       Path to node bearer token file\n"
           "  -v, --version             Show version and User-Agent\n"
           "  -h, --help                Show this help message\n",
           prog ? prog : "culse-agent");
}

int main(int argc, char **argv) {
    const char *hub_url = NULL;
    const char *token_file = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--hub") == 0 && i + 1 < argc) {
            hub_url = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
            token_file = argv[++i];
            continue;
        }
        CULSE_LOGE("agent", "unknown option: %s", argv[i]);
        print_usage(argv[0]);
        return 2;
    }

    CULSE_LOGI("agent", "culse-agent %s (ua=%s, hub=%s, token_file=%s)",
               CULSE_VERSION, CULSE_USER_AGENT,
               hub_url ? hub_url : "<unset>",
               token_file ? token_file : "<unset>");
    CULSE_LOGI("agent", "M0 skeleton ready; /proc + ZRAM collector and WS reporter arrive in M1/M2.");
    return 0;
}
