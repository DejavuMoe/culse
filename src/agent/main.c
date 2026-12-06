#include "culse/agent_client.h"
#include "culse/collector.h"
#include "culse/common.h"
#include "culse/version.h"

#if CULSE_HAVE_MBEDTLS
#include <mbedtls/build_info.h>
#if !defined(MBEDTLS_VERSION_MAJOR) || MBEDTLS_VERSION_MAJOR < 4
#error "culse requires mbedTLS >= 4.0 (PSA)"
#endif
#include <mbedtls/version.h>
#endif

#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void print_version(void) {
    printf("culse-agent %s (wire=%u, ua=%s, control_plane=none)\n",
           CULSE_VERSION, CULSE_WIRE_VERSION, CULSE_USER_AGENT);
#if CULSE_HAVE_MBEDTLS
    printf("tls: mbedtls=%s\n", mbedtls_version_get_string());
#else
    printf("tls: mbedtls=disabled\n");
#endif
}

static void print_usage(const char *prog) {
    printf("Usage: %s [OPTIONS]\n"
           "  --hub <ws://|wss://url>   Hub WebSocket endpoint (or CULSE_HUB)\n"
           "  --token-file <path>       Path to node bearer token file (recommended)\n"
           "  --token <token>           Node bearer token (or CULSE_TOKEN env)\n"
           "  --interval <ms>           Metrics report interval in ms (default: 2000)\n"
           "  --once                    Collect and print one telemetry snapshot, then exit\n"
           "  -v, --version             Show version and User-Agent\n"
           "  -h, --help                Show this help message\n",
           prog ? prog : "culse-agent");
}

static bool read_token_file(const char *path, char *out, size_t cap) {
    FILE *fp = fopen(path, "r");
    if (fp == NULL) return false;
    bool ok = (fgets(out, (int)cap, fp) != NULL);
    fclose(fp);
    if (!ok) return false;
    size_t len = strlen(out);
    while (len > 0U && isspace((unsigned char)out[len - 1U])) {
        out[--len] = '\0';
    }
    return len > 0U;
}

static int run_once_snapshot(void) {
    culse_collector_t c;
    culse_collector_init(&c);

    culse_msg_hello_t h;
    culse_msg_metrics_t m;
    (void)culse_collect_hello(&h);
    (void)culse_collect_metrics(&c, &m);

    struct timespec ts = { .tv_sec = 0, .tv_nsec = 120000000L };
    (void)nanosleep(&ts, NULL);
    (void)culse_collect_metrics(&c, &m);
    culse_collector_destroy(&c);

    double zram_ratio = (m.zram_compr_bytes > 0ULL)
        ? ((double)m.zram_orig_bytes / (double)m.zram_compr_bytes)
        : 0.0;

    printf("os=%s (%s) kernel=%s arch=%s virt=%s cores=%u quota_milli=%u boot_id=%s\n",
           h.os_full, h.os_family, h.kernel, h.arch, h.virt,
           h.cpu_cores, h.cpu_quota_milli, h.boot_id);
    printf("cpu=%.1f%% load=%.2f/%.2f/%.2f ram=%llu/%lluMiB swap=%llu/%lluMiB zram=%llu->%lluMiB(%.2fx) disk=%llu/%lluGiB conns=tcp:%u,udp:%u uptime=%llus\n",
           (double)m.cpu_permille / 10.0,
           (double)m.load1_x100 / 100.0,
           (double)m.load5_x100 / 100.0,
           (double)m.load15_x100 / 100.0,
           (unsigned long long)(m.mem_used_bytes / (1024ULL * 1024ULL)),
           (unsigned long long)(m.mem_total_bytes / (1024ULL * 1024ULL)),
           (unsigned long long)(m.swap_used_bytes / (1024ULL * 1024ULL)),
           (unsigned long long)(m.swap_total_bytes / (1024ULL * 1024ULL)),
           (unsigned long long)(m.zram_orig_bytes / (1024ULL * 1024ULL)),
           (unsigned long long)(m.zram_compr_bytes / (1024ULL * 1024ULL)),
           zram_ratio,
           (unsigned long long)(m.disk_used_bytes / (1024ULL * 1024ULL * 1024ULL)),
           (unsigned long long)(m.disk_total_bytes / (1024ULL * 1024ULL * 1024ULL)),
           m.tcp_conns, m.udp_conns,
           (unsigned long long)m.uptime_sec);
    return 0;
}

int main(int argc, char **argv) {
    const char *hub_url = getenv("CULSE_HUB");
    const char *token_file = NULL;
    const char *token_arg = getenv("CULSE_TOKEN");
    uint32_t interval_ms = 2000U;
    bool once = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            print_version();
            return 0;
        }
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--once") == 0) {
            once = true;
            continue;
        }
        if (strcmp(argv[i], "--hub") == 0 && i + 1 < argc) {
            hub_url = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--token-file") == 0 && i + 1 < argc) {
            token_file = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--token") == 0 && i + 1 < argc) {
            token_arg = argv[++i];
            continue;
        }
        if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            unsigned long v = strtoul(argv[++i], NULL, 10);
            if (v >= 500UL && v <= 60000UL) interval_ms = (uint32_t)v;
            continue;
        }
        CULSE_LOGE("agent", "unknown option: %s", argv[i]);
        print_usage(argv[0]);
        return 2;
    }

    if (once) {
        return run_once_snapshot();
    }

    char token_buf[256];
    memset(token_buf, 0, sizeof(token_buf));
    if (token_file != NULL) {
        if (!read_token_file(token_file, token_buf, sizeof(token_buf))) {
            CULSE_LOGE("agent", "failed to read token file: %s", token_file);
            return 1;
        }
    } else if (token_arg != NULL && token_arg[0] != '\0') {
        size_t n = strnlen(token_arg, sizeof(token_buf) - 1U);
        memcpy(token_buf, token_arg, n);
        token_buf[n] = '\0';
    }

    if (hub_url == NULL || hub_url[0] == '\0' || token_buf[0] == '\0') {
        CULSE_LOGE("agent", "--hub and (--token-file or --token) are required");
        print_usage(argv[0]);
        culse_wipe(token_buf, sizeof(token_buf));
        return 2;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    culse_agent_opts_t opts = {
        .hub_url = hub_url,
        .token = token_buf,
        .report_interval_ms = interval_ms,
        .keepalive_ms = 25000U,
        .connect_timeout_ms = 10000U
    };

    CULSE_LOGI("agent", "starting culse-agent %s (ua=%s)", CULSE_VERSION, CULSE_USER_AGENT);
    culse_agent_run_forever(&opts, &g_stop);
    culse_wipe(token_buf, sizeof(token_buf));
    CULSE_LOGI("agent", "culse-agent stopped cleanly");
    return 0;
}
