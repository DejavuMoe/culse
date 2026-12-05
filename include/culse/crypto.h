#ifndef CULSE_CRYPTO_H
#define CULSE_CRYPTO_H

#include "culse/common.h"
#include "culse/version.h"

/* Encoded password hash format: "argon2id$m=<kib>,t=<iter>,p=1$<salt_hex>$<hash_hex>" */
#define CULSE_PWHASH_MAX_LEN 192U

/* Hash an arbitrary token/secret with BLAKE2b-256 */
void culse_token_hash(const uint8_t *token, size_t token_len, uint8_t out_hash[CULSE_HASH_BYTES]);

/* Constant-time equality for 32-byte digests */
bool culse_consttime_eq32(const uint8_t a[CULSE_HASH_BYTES], const uint8_t b[CULSE_HASH_BYTES]);

/* Secure memory wipe */
void culse_wipe(void *ptr, size_t len);

/* Argon2id password hashing (default 32 MiB, 3 passes, 1 lane; tunable for tests) */
culse_err_t culse_password_hash(const char *password, size_t password_len,
                                uint32_t mem_kib, uint32_t passes,
                                char *out_encoded, size_t out_cap);

culse_err_t culse_password_verify(const char *password, size_t password_len,
                                  const char *encoded, bool *out_valid);

#endif /* CULSE_CRYPTO_H */
