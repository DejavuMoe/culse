#include "culse/geoip.h"
#include "culse/version.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#if CULSE_HAVE_MAXMINDDB
#include <maxminddb.h>
#endif

struct culse_geoip {
    bool mmdb_loaded;
#if CULSE_HAVE_MAXMINDDB
    MMDB_s mmdb;
#endif
};

typedef struct {
    const char *code;
    const char *name;
    double      lat;
    double      lon;
} geo_entry_t;

/* Built-in ISO 3166-1 alpha-2 centroid table (zero external API required) */
static const geo_entry_t k_countries[] = {
    {"AE", "阿联酋", 24.45, 54.37},   {"AR", "阿根廷", -34.60, -58.38},
    {"AT", "奥地利", 48.21, 16.37},   {"AU", "澳大利亚", -33.87, 151.21},
    {"BE", "比利时", 50.85, 4.35},    {"BG", "保加利亚", 42.70, 23.32},
    {"BR", "巴西", -23.55, -46.63},   {"CA", "加拿大", 43.65, -79.38},
    {"CH", "瑞士", 47.37, 8.54},      {"CL", "智利", -33.45, -70.66},
    {"CN", "中国", 31.23, 121.47},    {"CO", "哥伦比亚", 4.71, -74.07},
    {"CZ", "捷克", 50.08, 14.44},     {"DE", "德国", 50.11, 8.68},
    {"DK", "丹麦", 55.68, 12.57},     {"EE", "爱沙尼亚", 59.44, 24.75},
    {"ES", "西班牙", 40.42, -3.70},   {"FI", "芬兰", 60.17, 24.94},
    {"FR", "法国", 48.86, 2.35},      {"GB", "英国", 51.51, -0.13},
    {"GR", "希腊", 37.98, 23.73},     {"HK", "香港", 22.32, 114.17},
    {"HR", "克罗地亚", 45.81, 15.98}, {"HU", "匈牙利", 47.50, 19.04},
    {"ID", "印尼", -6.21, 106.85},    {"IE", "爱尔兰", 53.35, -6.26},
    {"IL", "以色列", 32.09, 34.78},   {"IN", "印度", 19.08, 72.88},
    {"IS", "冰岛", 64.15, -21.94},    {"IT", "意大利", 45.46, 9.19},
    {"JP", "日本", 35.68, 139.77},    {"KH", "柬埔寨", 11.56, 104.92},
    {"KR", "韩国", 37.57, 126.98},    {"KZ", "哈萨克斯坦", 43.24, 76.95},
    {"LT", "立陶宛", 54.69, 25.28},   {"LU", "卢森堡", 49.61, 6.13},
    {"LV", "拉脱维亚", 56.95, 24.11}, {"MD", "摩尔多瓦", 47.01, 28.86},
    {"MO", "澳门", 22.20, 113.54},    {"MX", "墨西哥", 19.43, -99.13},
    {"MY", "马来西亚", 3.14, 101.69}, {"NL", "荷兰", 52.37, 4.90},
    {"NO", "挪威", 59.91, 10.75},     {"NZ", "新西兰", -36.85, 174.76},
    {"PH", "菲律宾", 14.60, 120.98},  {"PL", "波兰", 52.23, 21.01},
    {"PT", "葡萄牙", 38.72, -9.14},   {"RO", "罗马尼亚", 44.43, 26.10},
    {"RS", "塞尔维亚", 44.82, 20.46}, {"RU", "俄罗斯", 55.76, 37.62},
    {"SE", "瑞典", 59.33, 18.07},     {"SG", "新加坡", 1.35, 103.82},
    {"SI", "斯洛文尼亚", 46.06, 14.51}, {"SK", "斯洛伐克", 48.15, 17.11},
    {"TH", "泰国", 13.76, 100.50},    {"TR", "土耳其", 41.01, 28.98},
    {"TW", "台湾", 25.03, 121.57},    {"UA", "乌克兰", 50.45, 30.52},
    {"UK", "英国", 51.51, -0.13},     {"US", "美国", 37.50, -98.50},
    {"VN", "越南", 10.82, 106.63},    {"ZA", "南非", -26.20, 28.05}
};

static void normalize_iso(const char *in, char out[8]) {
    size_t i = 0;
    if (in != NULL) {
        while (in[i] != '\0' && i < 2U) {
            out[i] = (char)toupper((unsigned char)in[i]);
            i++;
        }
    }
    out[i] = '\0';
}

bool culse_geoip_lookup_country(const char *iso2, char *out_name, size_t name_cap,
                                double *out_lat, double *out_lon) {
    char code[8];
    normalize_iso(iso2, code);
    if (code[0] == '\0') return false;

    for (size_t i = 0; i < sizeof(k_countries) / sizeof(k_countries[0]); i++) {
        if (strcmp(k_countries[i].code, code) == 0) {
            if (out_name != NULL && name_cap > 0U) {
                size_t n = strnlen(k_countries[i].name, name_cap - 1U);
                memcpy(out_name, k_countries[i].name, n);
                out_name[n] = '\0';
            }
            if (out_lat) *out_lat = k_countries[i].lat;
            if (out_lon) *out_lon = k_countries[i].lon;
            return true;
        }
    }
    return false;
}

culse_geoip_t *culse_geoip_open(culse_geoip_mode_t mode, const char *mmdb_path) {
    culse_geoip_t *g = calloc(1U, sizeof(*g));
    if (g == NULL) return NULL;

    if (mode != CULSE_GEOIP_MMDB || mmdb_path == NULL || mmdb_path[0] == '\0') {
        return g;
    }

#if CULSE_HAVE_MAXMINDDB
    int st = MMDB_open(mmdb_path, MMDB_MODE_MMAP, &g->mmdb);
    if (st == MMDB_SUCCESS) {
        g->mmdb_loaded = true;
        CULSE_LOGI("geoip", "loaded MaxMind DB (mmap): %s", mmdb_path);
    } else {
        CULSE_LOGW("geoip", "cannot open MMDB %s (%s); falling back to manual region",
                   mmdb_path, MMDB_strerror(st));
    }
#else
    CULSE_LOGW("geoip", "libmaxminddb not compiled in; using manual region mode");
#endif
    return g;
}

void culse_geoip_close(culse_geoip_t *g) {
    if (g == NULL) return;
#if CULSE_HAVE_MAXMINDDB
    if (g->mmdb_loaded) {
        MMDB_close(&g->mmdb);
        g->mmdb_loaded = false;
    }
#endif
    free(g);
}

bool culse_geoip_is_mmdb_active(const culse_geoip_t *g) {
    return g != NULL && g->mmdb_loaded;
}

void culse_geoip_resolve(const culse_geoip_t *g,
                         const char *manual_region,
                         bool has_manual_coords,
                         double manual_lat,
                         double manual_lon,
                         const char *peer_ip,
                         culse_geo_result_t *out) {
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    strcpy(out->source, "none");

    /* 1. Manual override ALWAYS takes precedence */
    if ((manual_region != NULL && manual_region[0] != '\0') || has_manual_coords) {
        normalize_iso(manual_region, out->region);
        strcpy(out->source, "manual");
        if (has_manual_coords) {
            out->lat = manual_lat;
            out->lon = manual_lon;
            out->has_coords = true;
            if (!culse_geoip_lookup_country(out->region, out->name, sizeof(out->name), NULL, NULL)) {
                strcpy(out->name, out->region[0] ? out->region : "Custom");
            }
        } else if (culse_geoip_lookup_country(out->region, out->name, sizeof(out->name),
                                              &out->lat, &out->lon)) {
            out->has_coords = true;
        } else {
            strcpy(out->name, out->region);
        }
        return;
    }

    /* 2. Optional local MaxMind .mmdb lookup */
#if CULSE_HAVE_MAXMINDDB
    if (g != NULL && g->mmdb_loaded && peer_ip != NULL && peer_ip[0] != '\0') {
        int gai_err = 0, mmdb_err = 0;
        MMDB_lookup_result_s res = MMDB_lookup_string((MMDB_s *)&g->mmdb, peer_ip, &gai_err, &mmdb_err);
        if (gai_err == 0 && mmdb_err == MMDB_SUCCESS && res.found_entry) {
            MMDB_entry_data_s ed;
            if (MMDB_get_value(&res.entry, &ed, "country", "iso_code", NULL) == MMDB_SUCCESS &&
                ed.has_data && ed.type == MMDB_DATA_TYPE_UTF8_STRING && ed.data_size >= 2U) {
                char iso[4] = { ed.utf8_string[0], ed.utf8_string[1], '\0', '\0' };
                normalize_iso(iso, out->region);
                strcpy(out->source, "mmdb");

                /* Prefer exact City DB coordinates if available, else country centroid */
                MMDB_entry_data_s dlat, dlon;
                if (MMDB_get_value(&res.entry, &dlat, "location", "latitude", NULL) == MMDB_SUCCESS &&
                    MMDB_get_value(&res.entry, &dlon, "location", "longitude", NULL) == MMDB_SUCCESS &&
                    dlat.has_data && dlon.has_data &&
                    dlat.type == MMDB_DATA_TYPE_DOUBLE && dlon.type == MMDB_DATA_TYPE_DOUBLE) {
                    out->lat = dlat.double_value;
                    out->lon = dlon.double_value;
                    out->has_coords = true;
                    if (!culse_geoip_lookup_country(out->region, out->name, sizeof(out->name), NULL, NULL)) {
                        strcpy(out->name, out->region);
                    }
                } else if (culse_geoip_lookup_country(out->region, out->name, sizeof(out->name),
                                                      &out->lat, &out->lon)) {
                    out->has_coords = true;
                } else {
                    strcpy(out->name, out->region);
                }
            }
        }
    }
#else
    (void)g;
    (void)peer_ip;
#endif
}
