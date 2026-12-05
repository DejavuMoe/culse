#ifndef CULSE_GEOIP_H
#define CULSE_GEOIP_H

#include "culse/common.h"

typedef struct culse_geoip culse_geoip_t;

typedef struct {
    char   region[8];    /* ISO 3166-1 alpha-2, uppercase, or "" */
    char   name[40];     /* Localized region label */
    double lat;
    double lon;
    bool   has_coords;
} culse_geo_result_t;

/*
 * Opens the local MaxMind database when the file is there. A missing file is the normal state of a
 * hub that has not downloaded one yet: the handle is still returned, with nothing loaded.
 */
culse_geoip_t *culse_geoip_open(const char *mmdb_path);
void culse_geoip_close(culse_geoip_t *g);
bool culse_geoip_is_mmdb_active(const culse_geoip_t *g);

/* Look up ISO alpha-2 country centroid from embedded table */
bool culse_geoip_lookup_country(const char *iso2, char *out_name, size_t name_cap,
                                double *out_lat, double *out_lon);

/*
 * The only way a node gets a region: ask the local .mmdb about its address. Returns false (out
 * zeroed) when no database is loaded or it has no country for the address. City databases give
 * exact coordinates; country databases fall back to the centroid table.
 */
bool culse_geoip_lookup_ip(const culse_geoip_t *g, const char *ip, culse_geo_result_t *out);

/* Label and centroid for a region code that was resolved earlier and stored with the node. */
void culse_geoip_describe(const char *region, culse_geo_result_t *out);

#endif /* CULSE_GEOIP_H */
