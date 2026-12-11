#include "culse/common.h"
#include "culse/crypto.h"
#include "culse/version.h"

#include "yyjson.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_version_and_clocks(void) {
    assert(strcmp(CULSE_USER_AGENT, "culse/0.1.9") == 0);
    assert(CULSE_WIRE_VERSION == 2U);
    assert(CULSE_MAX_FRAME_BYTES == 65536U);
    assert(CULSE_MAX_PING_TARGETS == 8U);
    assert(culse_now_utc_sec() > 1700000000LL);
    assert(culse_now_mono_ms() > 0ULL);
}

static void test_hex_and_random(void) {
    uint8_t raw[32];
    char hex[65];
    uint8_t decoded[32];
    size_t decoded_len = 0;

    assert(culse_random_bytes(raw, sizeof(raw)) == CULSE_OK);
    assert(culse_hex_encode(raw, sizeof(raw), hex, sizeof(hex)) == CULSE_OK);
    assert(strlen(hex) == 64U);
    assert(culse_hex_decode(hex, strlen(hex), decoded, sizeof(decoded), &decoded_len) == CULSE_OK);
    assert(decoded_len == sizeof(raw));
    assert(memcmp(raw, decoded, sizeof(raw)) == 0);

    /* Reject malformed hex */
    assert(culse_hex_decode("abc", 3, decoded, sizeof(decoded), &decoded_len) == CULSE_ERR_INVAL);
    assert(culse_hex_decode("zz", 2, decoded, sizeof(decoded), &decoded_len) == CULSE_ERR_INVAL);
}

static void test_token_hash_and_argon2id(void) {
    const char *tok = "culse_tk_test_0123456789abcdef";
    uint8_t h1[CULSE_HASH_BYTES];
    uint8_t h2[CULSE_HASH_BYTES];

    culse_token_hash((const uint8_t *)tok, strlen(tok), h1);
    culse_token_hash((const uint8_t *)tok, strlen(tok), h2);
    assert(culse_consttime_eq32(h1, h2));

    h2[0] ^= 0x01U;
    assert(!culse_consttime_eq32(h1, h2));

    /* Use low memory cost (1024 KiB, 2 passes) for fast unit testing */
    char encoded[CULSE_PWHASH_MAX_LEN];
    bool valid = false;
    assert(culse_password_hash("s3cr3t-culse-pass", 17, 1024U, 2U, encoded, sizeof(encoded)) == CULSE_OK);
    assert(strncmp(encoded, "argon2id$m=1024,t=2,p=1$", 24) == 0);

    assert(culse_password_verify("s3cr3t-culse-pass", 17, encoded, &valid) == CULSE_OK);
    assert(valid == true);

    assert(culse_password_verify("wrong-password", 14, encoded, &valid) == CULSE_OK);
    assert(valid == false);

    assert(culse_password_verify("x", 1, "not-a-valid-hash", &valid) == CULSE_ERR_PROTO);
    assert(valid == false);
}

static void test_yyjson_smoke(void) {
    const char *sample = "{\"node\":\"vie-g12\",\"cpu\":14,\"zram_ratio\":2.81}";
    yyjson_doc *doc = yyjson_read(sample, strlen(sample), 0);
    assert(doc != NULL);

    yyjson_val *root = yyjson_doc_get_root(doc);
    assert(yyjson_is_obj(root));
    assert(strcmp(yyjson_get_str(yyjson_obj_get(root, "node")), "vie-g12") == 0);
    assert(yyjson_get_int(yyjson_obj_get(root, "cpu")) == 14);
    yyjson_doc_free(doc);
}

int main(void) {
    test_version_and_clocks();
    test_hex_and_random();
    test_token_hash_and_argon2id();
    test_yyjson_smoke();
    printf("PASS: test_common (4 suites)\n");
    return 0;
}
