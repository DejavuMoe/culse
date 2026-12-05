#include "culse/crypto.h"

#include "monocypher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CULSE_ARGON2_SALT_BYTES 16U
#define CULSE_ARGON2_MIN_KIB    64U
#define CULSE_ARGON2_MAX_KIB    (256U * 1024U)
#define CULSE_ARGON2_MAX_PASSES 32U

void culse_token_hash(const uint8_t *token, size_t token_len, uint8_t out_hash[CULSE_HASH_BYTES]) {
    crypto_blake2b(out_hash, CULSE_HASH_BYTES, token, token_len);
}

bool culse_consttime_eq32(const uint8_t a[CULSE_HASH_BYTES], const uint8_t b[CULSE_HASH_BYTES]) {
    return crypto_verify32(a, b) == 0;
}

void culse_wipe(void *ptr, size_t len) {
    if (ptr != NULL && len > 0) {
        crypto_wipe(ptr, len);
    }
}

static culse_err_t run_argon2id(const char *password, size_t password_len,
                                const uint8_t salt[CULSE_ARGON2_SALT_BYTES],
                                uint32_t mem_kib, uint32_t passes,
                                uint8_t out_hash[CULSE_HASH_BYTES]) {
    if (password == NULL || mem_kib < CULSE_ARGON2_MIN_KIB || mem_kib > CULSE_ARGON2_MAX_KIB ||
        passes == 0U || passes > CULSE_ARGON2_MAX_PASSES || password_len > 1024U) {
        return CULSE_ERR_INVAL;
    }

    size_t work_bytes = (size_t)mem_kib * 1024U;
    void *work_area = malloc(work_bytes);
    if (work_area == NULL) {
        return CULSE_ERR_NOMEM;
    }

    crypto_argon2_config cfg = {
        .algorithm = CRYPTO_ARGON2_ID,
        .nb_blocks = mem_kib,
        .nb_passes = passes,
        .nb_lanes  = 1U
    };
    crypto_argon2_inputs inp = {
        .pass      = (const uint8_t *)password,
        .salt      = salt,
        .pass_size = (uint32_t)password_len,
        .salt_size = CULSE_ARGON2_SALT_BYTES
    };

    crypto_argon2(out_hash, CULSE_HASH_BYTES, work_area, cfg, inp, crypto_argon2_no_extras);
    crypto_wipe(work_area, work_bytes);
    free(work_area);
    return CULSE_OK;
}

culse_err_t culse_password_hash(const char *password, size_t password_len,
                                uint32_t mem_kib, uint32_t passes,
                                char *out_encoded, size_t out_cap) {
    if (password == NULL || out_encoded == NULL || out_cap < CULSE_PWHASH_MAX_LEN) {
        return CULSE_ERR_INVAL;
    }

    uint8_t salt[CULSE_ARGON2_SALT_BYTES];
    uint8_t digest[CULSE_HASH_BYTES];
    char salt_hex[CULSE_ARGON2_SALT_BYTES * 2U + 1U];
    char hash_hex[CULSE_HASH_BYTES * 2U + 1U];

    culse_err_t err = culse_random_bytes(salt, sizeof(salt));
    if (err != CULSE_OK) {
        return err;
    }

    err = run_argon2id(password, password_len, salt, mem_kib, passes, digest);
    if (err != CULSE_OK) {
        crypto_wipe(salt, sizeof(salt));
        return err;
    }

    (void)culse_hex_encode(salt, sizeof(salt), salt_hex, sizeof(salt_hex));
    (void)culse_hex_encode(digest, sizeof(digest), hash_hex, sizeof(hash_hex));

    int n = snprintf(out_encoded, out_cap, "argon2id$m=%u,t=%u,p=1$%s$%s",
                     mem_kib, passes, salt_hex, hash_hex);

    crypto_wipe(salt, sizeof(salt));
    crypto_wipe(digest, sizeof(digest));
    crypto_wipe(salt_hex, sizeof(salt_hex));
    crypto_wipe(hash_hex, sizeof(hash_hex));

    if (n < 0 || (size_t)n >= out_cap) {
        return CULSE_ERR_LIMIT;
    }
    return CULSE_OK;
}

culse_err_t culse_password_verify(const char *password, size_t password_len,
                                  const char *encoded, bool *out_valid) {
    if (password == NULL || encoded == NULL || out_valid == NULL) {
        return CULSE_ERR_INVAL;
    }
    *out_valid = false;

    uint32_t mem_kib = 0;
    uint32_t passes = 0;
    uint32_t lanes = 0;
    char salt_hex[CULSE_ARGON2_SALT_BYTES * 2U + 1U];
    char hash_hex[CULSE_HASH_BYTES * 2U + 1U];

    if (sscanf(encoded, "argon2id$m=%u,t=%u,p=%u$%32[0-9a-fA-F]$%64[0-9a-fA-F]",
               &mem_kib, &passes, &lanes, salt_hex, hash_hex) != 5) {
        return CULSE_ERR_PROTO;
    }
    if (lanes != 1U || strlen(salt_hex) != CULSE_ARGON2_SALT_BYTES * 2U ||
        strlen(hash_hex) != CULSE_HASH_BYTES * 2U) {
        return CULSE_ERR_PROTO;
    }

    uint8_t salt[CULSE_ARGON2_SALT_BYTES];
    uint8_t expected[CULSE_HASH_BYTES];
    uint8_t actual[CULSE_HASH_BYTES];
    size_t decoded_len = 0;

    culse_err_t err = culse_hex_decode(salt_hex, strlen(salt_hex), salt, sizeof(salt), &decoded_len);
    if (err != CULSE_OK || decoded_len != sizeof(salt)) {
        return CULSE_ERR_PROTO;
    }
    err = culse_hex_decode(hash_hex, strlen(hash_hex), expected, sizeof(expected), &decoded_len);
    if (err != CULSE_OK || decoded_len != sizeof(expected)) {
        return CULSE_ERR_PROTO;
    }

    err = run_argon2id(password, password_len, salt, mem_kib, passes, actual);
    if (err == CULSE_OK) {
        *out_valid = culse_consttime_eq32(expected, actual);
    }

    crypto_wipe(salt, sizeof(salt));
    crypto_wipe(expected, sizeof(expected));
    crypto_wipe(actual, sizeof(actual));
    return err;
}
