#include "culse/hub.h"

#include <string.h>

static const uint8_t k_stub_html[] =
    "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<title>culse</title>"
    "<style>body{background:#0a0b0b;color:#d8dfd4;font:13px/1.6 ui-monospace,monospace;padding:24px}</style>"
    "</head><body><h1>culse-hub</h1>"
    "<p>M3 backend online. Frontend assets embed in M4.</p>"
    "<p>Inspect live state: <a style=\"color:#7ce08a\" href=\"/api/state\">/api/state</a></p>"
    "</body></html>";

static const culse_asset_t k_stub_assets[] = {
    { "/", "text/html; charset=utf-8", k_stub_html, sizeof(k_stub_html) - 1U, false },
    { "/index.html", "text/html; charset=utf-8", k_stub_html, sizeof(k_stub_html) - 1U, false }
};

const culse_asset_t *culse_asset_find(const char *path) {
    if (path == NULL) return NULL;
    for (size_t i = 0; i < sizeof(k_stub_assets) / sizeof(k_stub_assets[0]); i++) {
        if (strcmp(k_stub_assets[i].path, path) == 0) {
            return &k_stub_assets[i];
        }
    }
    return NULL;
}
