/* libFuzzer harness: HTTP head parsers, URL parser and WebSocket frame decoder. */
#include "culse/http.h"
#include "culse/ws.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    culse_http_req_t req;
    culse_http_resp_t resp;
    culse_ws_frame_t frame;
    (void)culse_http_parse_request((const char *)data, size, &req);
    (void)culse_http_parse_response((const char *)data, size, &resp);
    (void)culse_http_find_head_end((const char *)data, size);
    (void)culse_ws_decode_frame(data, size, true, &frame);
    (void)culse_ws_decode_frame(data, size, false, &frame);

    char *s = malloc(size + 1U);
    if (s == NULL) return 0;
    memcpy(s, data, size);
    s[size] = '\0';
    culse_url_t url;
    (void)culse_url_parse(s, &url);
    free(s);
    return 0;
}
