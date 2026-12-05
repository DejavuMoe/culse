#ifndef CULSE_AUTH_H
#define CULSE_AUTH_H

#include "culse/common.h"
#include "culse/config.h"
#include "culse/crypto.h"

#define CULSE_MAX_SESSIONS   32U
#define CULSE_MAX_RATELIMIT  64U
#define CULSE_SID_HEX_LEN    64U
#define CULSE_SESSION_TTL    86400LL

typedef struct {
    char    node_id[32];
    uint8_t token_hash[CULSE_HASH_BYTES];
} culse_node_secret_t;

typedef struct {
    char    sid[CULSE_SID_HEX_LEN + 1U];
    int64_t expires_at;
} culse_session_t;

typedef struct {
    char    ip[64];
    int64_t window_start;
    uint32_t fails;
    int64_t locked_until;
} culse_ratelimit_t;

typedef struct {
    char                secrets_path[256];
    char                admin_pw_hash[CULSE_PWHASH_MAX_LEN];
    char                telegram_bot_token[128];
    char                webhook_secret[128];
    size_t              node_secret_count;
    culse_node_secret_t node_secrets[CULSE_MAX_NODES];

    culse_session_t     sessions[CULSE_MAX_SESSIONS];
    culse_ratelimit_t   ratelimits[CULSE_MAX_RATELIMIT];

    uint32_t            argon2_mem_kib;
    uint32_t            argon2_passes;
} culse_auth_t;

void culse_auth_init(culse_auth_t *auth, const char *secrets_path);
culse_err_t culse_auth_load_or_bootstrap(culse_auth_t *auth, const char *initial_pw_opt,
                                         char *out_generated_pw, size_t gen_cap);
culse_err_t culse_auth_save(const culse_auth_t *auth);

/* Admin password & session management (with per-IP brute-force rate limit) */
culse_err_t culse_auth_set_password(culse_auth_t *auth, const char *new_pw);
culse_err_t culse_auth_login(culse_auth_t *auth, const char *client_ip,
                             const char *password, char out_sid[CULSE_SID_HEX_LEN + 1U]);
bool culse_auth_verify_session(culse_auth_t *auth, const char *sid);
void culse_auth_logout(culse_auth_t *auth, const char *sid);

/* Node bearer token management (BLAKE2b-256 + constant-time verify) */
culse_err_t culse_auth_issue_node_token(culse_auth_t *auth, const char *node_id,
                                        char *out_plaintext_token, size_t out_cap);
culse_err_t culse_auth_revoke_node_token(culse_auth_t *auth, const char *node_id);
bool culse_auth_verify_node_token(const culse_auth_t *auth, const char *bearer_token,
                                  char *out_node_id, size_t node_id_cap);

#endif /* CULSE_AUTH_H */
