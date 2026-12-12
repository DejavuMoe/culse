/* libFuzzer harness: every wire decoder on arbitrary bytes. Build with `make fuzz`. */
#include "culse/wire.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    culse_wire_hdr_t hdr;
    culse_msg_hello_t hello;
    culse_msg_metrics_t metrics;
    culse_msg_ping_result_t pr;
    culse_msg_ack_t ack;
    culse_msg_ping_config_t pc;
    (void)culse_wire_peek_header(data, size, &hdr);
    (void)culse_wire_decode_hello(data, size, &hdr, &hello);
    (void)culse_wire_decode_metrics(data, size, &hdr, &metrics);
    (void)culse_wire_decode_ping_result(data, size, &hdr, &pr);
    (void)culse_wire_decode_ack(data, size, &hdr, &ack);
    (void)culse_wire_decode_ping_config(data, size, &hdr, &pc);
    return 0;
}
