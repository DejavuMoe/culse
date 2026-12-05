#ifndef CULSE_GEOIP_H
#define CULSE_GEOIP_H

#include "culse/common.h"
#include "culse/config.h"

typedef struct culse_geoip culse_geoip_t;

typedef struct {
    char   region[8];    /* ISO 3166-1 alpha-2, uppercase, or "" */
    char   name[40];     /* Localized region label */
    double lat;
    double lon;
    bool   has_coords;
    char   source[12];   /* "manual" | "mmdb" | "none" */
} culse_geo_result_t;

culse_geoip_t *culse_geoip_open(culse_geoip_mode_t mode, const char *mmdb_path);
void culse_geoip_close(culse_geoip_t *g);
bool culse_geoip_is_mmdb_active(const culse_geoip_t *g);

/* Look up ISO alpha-2 country centroid from embedded table */
bool culse_geoip_lookup_country(const char *iso2, char *out_name, size_t name_cap,
                                double *out_lat, double *out_lon);

/*
 * Resolve final node geography:
 *   1. Manual region / coords ALWAYS take precedence.
 *   2. If manual region is empty and MMDB is open, query local .mmdb for peer_ip.
 *   3. Otherwise return source="none".
 */
void culse_geoip_resolve(const culse_geoip_t *g,
                         const char *manual_region,
                         bool has_manual_coords,
                         double manual_lat,
                         double manual_lon,
                         const char *peer_ip,
                         culse_geo_result_t *out);

#endif /* CULSE_GEOIP_H */
